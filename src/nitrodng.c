// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitrodng: see nitrodng.h
#include "nitrodng.h"
#include "nitro_os.h"   // parallel loop (a thread pool)
#include "tiff.h"       // the TIFF directory (shared with nitrotiff, nitrojpeg ...)

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>


// ---------------------------------------------------------------------------
// TIFF (tiff.h)

static int ival(const Tiff *t, Entry e, uint32_t k) {   // as an int (absurd values clamped)
    double v = tiff_val(t, e, k);
    return v < -1e9 ? -1000000000 : v > 1e9 ? 1000000000 : (int)v;
}

static int invert3(const double m[9], double r[9]) {
    double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
                 m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (fabs(det) < 1e-12) return -1;
    r[0] = (m[4] * m[8] - m[5] * m[7]) / det;
    r[1] = (m[2] * m[7] - m[1] * m[8]) / det;
    r[2] = (m[1] * m[5] - m[2] * m[4]) / det;
    r[3] = (m[5] * m[6] - m[3] * m[8]) / det;
    r[4] = (m[0] * m[8] - m[2] * m[6]) / det;
    r[5] = (m[2] * m[3] - m[0] * m[5]) / det;
    r[6] = (m[3] * m[7] - m[4] * m[6]) / det;
    r[7] = (m[1] * m[6] - m[0] * m[7]) / det;
    r[8] = (m[0] * m[4] - m[1] * m[3]) / det;
    return 0;
}

// ---------------------------------------------------------------------------
// Panasonic RW2: a TIFF header of its own ("IIU\0"), the sensor's tags in IFD0

// The file has no colour matrix: one serves every camera, Adobe's for the DC-GX9 (a 20 MP Four Thirds
// sensor; as LibRaw lists it), XYZ -> camera like a DNG's ColorMatrix. The exposure (stops): with it the
// GX9's raw pictures are as bright as its own JPEGs (in the mean, of nine).
static const float g_pana_xyz[9] = {0.7564f, -0.2263f, -0.0606f, -0.3148f, 1.1239f, 0.2177f, -0.0540f, 0.1435f, 0.4853f};
static const float g_pana_exposure = 0.9f;

// Format 8's tags: vectors (a SHORT count, then the values: SHORTs or LONGs) in UNDEFINED entries. Its k-th value.
static int pana_vec(const Tiff *t, uint32_t ifd, unsigned want, int size, uint32_t k, uint32_t *v) {
    Entry e = tag(t, ifd, want);
    if (!e.found || e.type != 7 || e.count < 2 || k >= t16(t, e.pos) || 2 + ((uint64_t)k + 1) * (uint64_t)size > e.count) return -1;
    *v = size == 2 ? t16(t, e.pos + 2 + 2 * (size_t)k) : t32(t, e.pos + 2 + 4 * (size_t)k);
    return 0;
}

typedef struct {
    uint32_t off, bits;   // where its data is in the file, how many bits
    int x, y, w, h;       // its place in the raw image
} PanaStrip;

static int pana8_strip(const Tiff *t, uint32_t ifd, uint32_t k, PanaStrip *s) {
    uint32_t xy, w, h;
    if (pana_vec(t, ifd, 0x44, 4, k, &s->off) || pana_vec(t, ifd, 0x45, 4, k, &xy) || pana_vec(t, ifd, 0x46, 4, k, &s->bits) ||
        pana_vec(t, ifd, 0x47, 2, k, &w) || pana_vec(t, ifd, 0x48, 2, k, &h))
        return -1;
    s->x = (int)(xy & 0xffff);
    s->y = (int)(xy >> 16);
    s->w = (int)w;
    s->h = (int)h;
    return 0;
}

// Format 8's code table (tag 0x40: a count, then the length and the code of each difference category, SHORTs)
// into lut (if not NULL; 65536 entries): the next *bits bits (the longest code's length) -> length | category
// << 8, 0: no code. The first code that matches wins (they need not be a prefix code). Returns 0 if it is a sane
// table.
static int pana8_table(const Tiff *t, uint32_t ifd, uint16_t *lut, int *bits) {
    Entry e = tag(t, ifd, 0x40);
    if (!e.found || e.count < 2) return -1;
    int n = (int)t16(t, e.pos), lmax = 1;
    if (n < 1 || n > 17 || e.count < 2 + 4 * (uint32_t)n) return -1;
    for (int i = 0; i < n; i++) {
        unsigned l = t16(t, e.pos + 2 + 4 * (size_t)i), c = t16(t, e.pos + 4 + 4 * (size_t)i);
        if (l < 1 || l > 16 || c >> l) return -1;
        lmax = MAX(lmax, (int)l);
    }
    if (lut) memset(lut, 0, ((size_t)1 << lmax) * sizeof *lut);   // (the table of the longest code's bits: in L1)
    for (int i = n - 1; lut && i >= 0; i--) {
        unsigned l = t16(t, e.pos + 2 + 4 * (size_t)i), c = t16(t, e.pos + 4 + 4 * (size_t)i);
        for (unsigned k = c << (lmax - (int)l), end = (c + 1) << (lmax - (int)l); k < end; k++) lut[k] = (uint16_t)(l | (unsigned)i << 8);
    }
    if (bits) *bits = lmax;
    return 0;
}

// Format 8 as nitrodng decodes it: no tone curve (0x39 slopes all 65536, 0x3A points all 0), no shift (0x41), no
// clipping (0x3B); strips at even places and of even sizes, inside the image and covering it (none over another).
static int pana8_check(const Tiff *t, uint32_t ifd, const ndng_info *in) {
    uint32_t v, k;
    for (k = 0; !pana_vec(t, ifd, 0x39, 4, k, &v); k++)
        if (v != 65536) return -1;
    for (k = 0; !pana_vec(t, ifd, 0x3A, 4, k, &v); k++)
        if (v) return -1;
    for (k = 0; !pana_vec(t, ifd, 0x41, 2, k, &v); k++)
        if (v) return -1;
    if (tag(t, ifd, 0x3B).found && ival(t, tag(t, ifd, 0x3B), 0) != 65535) return -1;
    int ns = ival(t, tag(t, ifd, 0x42), 0) * ival(t, tag(t, ifd, 0x43), 0);
    if (ns < 1 || ns > 256 || pana8_table(t, ifd, NULL, NULL)) return -1;
    PanaStrip s[256];
    uint64_t area = 0;
    for (int i = 0; i < ns; i++) {
        PanaStrip *a = &s[i];
        if (pana8_strip(t, ifd, (uint32_t)i, a) || (a->x | a->y | a->w | a->h) & 1 || a->w < 2 || a->h < 2 ||
            a->x + a->w > in->raw_w || a->y + a->h > in->raw_h)
            return -1;
        for (int j = 0; j < i; j++)
            if (a->x < s[j].x + s[j].w && s[j].x < a->x + a->w && a->y < s[j].y + s[j].h && s[j].y < a->y + a->h) return -1;
        area += (uint64_t)a->w * a->h;
    }
    return area == (uint64_t)in->raw_w * in->raw_h ? 0 : -1;
}

static int rw2_info(const uint8_t *data, size_t len, ndng_info *in) {
    Tiff t = {data, len, 1};
    uint32_t ifd0 = t32(&t, 4);
    #define V(TAG) ival(&t, tag(&t, ifd0, TAG), 0)
    // raw formats 4 - 8 (the others: the preview JPEG, nitrojpeg), at the bits per sample each is known with
    int fmt = V(0x2D), bps = tag(&t, ifd0, 0x0A).found ? V(0x0A) : 12;
    if (!tag(&t, ifd0, 0x118).found || (fmt == 4 ? bps != 12 : fmt == 5 || fmt == 6 ? bps != 12 && bps != 14 :
                                        fmt == 7 ? bps != 14 : fmt == 8 ? bps < 8 || bps > 16 : 1))
        return -1;
    in->raw_w = V(0x02);
    in->raw_h = V(0x03);
    if (in->raw_w < 16 || in->raw_h < 16 || in->raw_w > 65535 || in->raw_h > 65535) return -1;
    int np = fmt == 6 ? (bps == 14 ? 11 : 14) : 128 / bps;   // formats 5 - 7: samples in a packet, rows of whole packets
    if (fmt >= 5 && fmt <= 7 && in->raw_w % np) return -1;
    if (fmt == 8 && pana8_check(&t, ifd0, in)) return -1;
    in->pana_fmt = fmt;
    in->raw_off = (uint32_t)tiff_u32(&t, tag(&t, ifd0, 0x118), 0);
    if (!in->raw_off || in->raw_off >= len) return -1;
    in->area[0] = V(0x04);   // the sensor's borders: top, left, bottom, right
    in->area[1] = V(0x05);
    in->area[2] = V(0x06);
    in->area[3] = V(0x07);
    int aw = in->area[3] - in->area[1], ah = in->area[2] - in->area[0];
    if (in->area[0] < 0 || in->area[1] < 0 || in->area[2] > in->raw_h || in->area[3] > in->raw_w || aw < 8 || ah < 8) return -1;
    in->crop[2] = in->width = aw;
    in->crop[3] = in->height = ah;
    static const int pat[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};   // RGGB, GRBG, GBRG, BGGR
    int p = V(0x09);
    memcpy(in->cfa, pat[p >= 1 && p <= 4 ? p - 1 : 0], sizeof in->cfa);
    in->compression = 34316;
    in->bps = bps;
    // the black levels of red, green, blue: up to format 4 15 less than the sensor's (as rawspeed reads them)
    int black[3] = {V(0x1C), V(0x1D), V(0x1E)}, add = fmt <= 4 ? 15 : 0;
    for (int i = 0; i < 4; i++) in->black[i] = (float)(black[in->cfa[i]] + add);
    in->white = V(0x0E) > black[1] + add ? (float)V(0x0E) : (float)((1 << bps) - 1);
    int wb[3] = {V(0x24), V(0x25), V(0x26)};   // the camera's white balance: the colours' gains (red, green, blue)
    if (!wb[0] || !wb[1] || !wb[2]) wb[0] = V(0x11), wb[1] = 256, wb[2] = V(0x12);   // (older cameras: red, blue / 256)
    for (int c = 0; c < 3; c++) in->neutral[c] = wb[0] && wb[1] && wb[2] ? (float)wb[1] / (float)wb[c] : 1;
    memcpy(in->cam_xyz, g_pana_xyz, sizeof in->cam_xyz);
    in->exposure = g_pana_exposure;
    int o = V(0x112);
    in->orientation = o >= 1 && o <= 8 ? o : 1;
    in->kind = NDNG_RW2;
    #undef V
    return 0;
}

// ---------------------------------------------------------------------------
// Sony ARW: a TIFF file, IFD0 the camera's JPEG, its SubIFD the raw image; the sensor's levels and the white
// balance in the SR2 directory, encrypted

// No colour matrix in the file (SR2's is one for the camera's JPEGs): Adobe's for the ILCE-6300 (as LibRaw lists
// it) serves every camera, XYZ -> camera like a DNG's ColorMatrix.
static const float g_sony_xyz[9] = {0.5973f, -0.1695f, -0.0419f, -0.3826f, 1.1797f, 0.2293f, -0.0639f, 0.1398f, 0.5789f};
static const float g_sony_exposure = 0.3f;   // (the raw pictures as bright as the camera's JPEGs, in the mean of six)

static uint32_t val32(const Tiff *t, Entry e) {   // a 4-byte value (a LONG, or 4 BYTEs)
    return e.found && (uint64_t)tiff_type_size[e.type] * e.count == 4 ? t32(t, e.pos) : 0;
}

// The SR2 directory (IFD0's tag 0xC634 -> the SR2Private directory: 0x7200 its offset, 0x7201 its length, 0x7221
// the key), decrypted into a copy of the file's first bytes up to its end (its offsets are the file's): NULL if
// there is none. The key drives a stream of words (as dcraw's sony_decrypt makes it) XORed onto the data's.
static uint8_t *sony_sr2(const Tiff *t, uint32_t ifd0, size_t *n, uint32_t *ifd) {
    uint32_t priv = val32(t, tag(t, ifd0, 0xC634));
    uint32_t off = val32(t, tag(t, priv, 0x7200)), cnt = val32(t, tag(t, priv, 0x7201)), key = val32(t, tag(t, priv, 0x7221));
    if (!priv || !off || cnt < 14 || off > t->len || cnt > t->len - off || off + (uint64_t)cnt > (1u << 22)) return NULL;
    uint8_t *b = calloc((size_t)off + cnt, 1);
    if (!b) return NULL;
    memcpy(b + off, t->d + off, cnt);
    uint32_t pad[128];
    for (int i = 0; i < 4; i++) pad[i] = key = key * 48828125u + 1;
    pad[3] = pad[3] << 1 | (pad[0] ^ pad[2]) >> 31;
    for (int i = 4; i < 127; i++) pad[i] = (pad[i - 4] ^ pad[i - 2]) << 1 | (pad[i - 3] ^ pad[i - 1]) >> 31;
    uint8_t *q = b + off;
    for (uint32_t w = 0, p = 128; w < cnt / 4; w++, p++, q += 4) {   // (big-endian words)
        uint32_t s = pad[(p - 1) & 127] = pad[p & 127] ^ pad[(p + 64) & 127];
        q[0] ^= (uint8_t)(s >> 24);
        q[1] ^= (uint8_t)(s >> 16);
        q[2] ^= (uint8_t)(s >> 8);
        q[3] ^= (uint8_t)s;
    }
    *n = (size_t)off + cnt;
    *ifd = off;
    return b;
}

// A Sony's raw image in one strip, by the SubIFD's compression and the strip's bytes a sample: the "compressed RAW"
// (32767, a byte per sample and the tone curve tag 0x7010), the uncompressed of the newer cameras (1, two bytes,
// little-endian) and of the older ones (32767, 12 bits packed: the A900's). Not the A100 - A350's ARW 1 (32767,
// Huffman-coded) or the lossless ones (JPEG tiles).
static int arw_info(const uint8_t *data, size_t len, ndng_info *in) {
    Tiff t = {data, len, data[0] == 'I'};
    uint32_t ifd0 = t32(&t, 4), sub = tiff_u32(&t, tag(&t, ifd0, 0x14A), 0);
    Entry make = tag(&t, ifd0, 0x10F), so = tag(&t, sub, 0x111), sc = tag(&t, sub, 0x117), knee = tag(&t, sub, 0x7010);
    if (!make.found || make.count < 4 || memcmp(data + make.pos, "SONY", 4) || !sub) return -1;
    #define V(TAG) ival(&t, tag(&t, sub, TAG), 0)
    in->raw_w = V(0x100);
    in->raw_h = V(0x101);
    // rows of whole 32-sample groups, one strip
    uint64_t px = (uint64_t)in->raw_w * in->raw_h, bytes = tiff_u32(&t, sc, 0);
    int comp = V(0x103);
    in->sony_fmt = comp == 32767 && bytes == px ? 0 : comp == 1 && bytes == 2 * px ? 1 : comp == 32767 && bytes * 2 == px * 3 ? 2 : -1;
    if (in->sony_fmt < 0 || in->raw_w < 64 || in->raw_h < 16 || in->raw_w > 65535 || in->raw_h > 65535 || in->raw_w % 32 ||
        so.count != 1 || sc.count != 1 || (in->sony_fmt == 0 && knee.count != 4))
        return -1;
    in->raw_off = tiff_u32(&t, so, 0);   // (it may lie beyond a header: ndng_decode checks)
    for (int i = 0; i < 4; i++) in->sony_knee[i] = (uint16_t)tiff_u32(&t, knee, (uint32_t)i);
    Entry pat = tag(&t, sub, 0x828E);
    int seen[3] = {0};
    for (int i = 0; i < 4; i++) {
        in->cfa[i] = pat.count == 4 ? ival(&t, pat, (uint32_t)i) : -1;
        if (in->cfa[i] < 0 || in->cfa[i] > 2) return -1;
        seen[in->cfa[i]]++;
    }
    if (!in->raw_off || seen[0] != 1 || seen[1] != 2 || seen[2] != 1) return -1;
    #undef V
    // the sensor's columns are fewer than the groups hold: the last ones are copies (24 on an ILCE-6300, 30 on an
    // ILCE-5000), the last group is left out
    in->area[2] = in->crop[3] = in->height = in->raw_h;
    in->area[3] = in->crop[2] = in->width = in->raw_w - 32;
    in->compression = 32767;
    in->bps = 14;
    // levels, white balance (SR2: the newer cameras' tags, else the older ones'; levels as the tone curve gives them)
    size_t n;
    uint32_t ifd;
    uint8_t *sr2 = sony_sr2(&t, ifd0, &n, &ifd);
    if (!sr2) return -1;
    Tiff s = {sr2, n, t.le};
    Entry bl = tag(&s, ifd, 0x7310), wl = tag(&s, ifd, 0x787F), wb = tag(&s, ifd, 0x7313);
    if (!bl.found) bl = tag(&s, ifd, 0x7300);
    int rggb = wb.found, lv[4], g[4];   // (R G G B, or 0x7303's G R B G)
    if (!rggb) wb = tag(&s, ifd, 0x7303);
    for (int i = 0; i < 4; i++) {
        lv[i] = bl.count == 4 ? ival(&s, bl, (uint32_t)i) : 512;
        g[i] = wb.count == 4 ? ival(&s, wb, (uint32_t)i) : 0;
    }
    float white = wl.found ? (float)ival(&s, wl, 0) : 16300;
    free(sr2);
    int gain[3] = {rggb ? g[0] : g[1], rggb ? g[1] : g[0], rggb ? g[3] : g[2]};   // red, green, blue
    int lvc[3] = {lv[0], (lv[1] + lv[2]) / 2, lv[3]};
    for (int i = 0; i < 4; i++) in->black[i] = (float)lvc[in->cfa[i]];
    in->white = white > lvc[1] ? white : 16300;
    for (int c = 0; c < 3; c++) in->neutral[c] = gain[0] > 0 && gain[1] > 0 && gain[2] > 0 ? (float)gain[1] / (float)gain[c] : 1;
    memcpy(in->cam_xyz, g_sony_xyz, sizeof in->cam_xyz);
    in->exposure = g_sony_exposure;
    int o = ival(&t, tag(&t, ifd0, 0x112), 0);
    in->orientation = o >= 1 && o <= 8 ? o : 1;
    in->kind = NDNG_ARW;
    return 0;
}

int ndng_read_info(const uint8_t *data, size_t len, ndng_info *info) {
    memset(info, 0, sizeof *info);
    if (len >= 16 && !memcmp(data, "IIU\0", 4)) return rw2_info(data, len, info);
    if (len < 16 || !(data[0] == data[1] && (data[0] == 'I' || data[0] == 'M'))) return -1;
    Tiff t = {data, len, data[0] == 'I'};
    if (t16(&t, 2) != 42) return -1;
    uint32_t ifd0 = t32(&t, 4);
    if (!tag(&t, ifd0, 0xC612).found) return arw_info(data, len, info);   // DNGVersion: a DNG (else a Sony ARW?)
    // the raw image: the directory (IFD0 or a SubIFD) with NewSubfileType 0
    uint32_t raw = 0;
    if (!tag(&t, ifd0, 0xFE).found || tiff_val(&t, tag(&t, ifd0, 0xFE), 0) == 0) raw = ifd0;
    Entry sub = tag(&t, ifd0, 0x14A);
    for (uint32_t i = 0; !raw && i < sub.count && i < 16; i++) {
        uint32_t s = sub.count == 1 ? (sub.type == 4 || sub.type == 13 ? t32(&t, sub.pos) : 0) : t32(&t, sub.pos + 4 * i);
        if (s && tiff_val(&t, tag(&t, s, 0xFE), 0) == 0) raw = s;
    }
    if (!raw) return -1;
    info->raw_w = ival(&t, tag(&t, raw, 0x100), 0);
    info->raw_h = ival(&t, tag(&t, raw, 0x101), 0);
    info->compression = ival(&t, tag(&t, raw, 0x103), 0);
    info->bps = ival(&t, tag(&t, raw, 0x102), 0);
    if (tiff_val(&t, tag(&t, raw, 0x106), 0) != 32803 || tiff_val(&t, tag(&t, raw, 0x115), 0) > 1) return -1;   // CFA, 1 sample
    if (tag(&t, raw, 0x153).found && tiff_val(&t, tag(&t, raw, 0x153), 0) != 1) return -1;              // unsigned ints
    if (info->compression != 1 && info->compression != 7) return -1;
    if (info->compression == 1 && info->bps != 8 && info->bps != 16) return -1;
    if (info->raw_w < 16 || info->raw_h < 16 || info->raw_w > 65535 || info->raw_h > 65535) return -1;
    // 2x2 CFA
    Entry dim = tag(&t, raw, 0x828D), pat = tag(&t, raw, 0x828E);
    if (!pat.found || pat.count != 4 || (dim.found && (tiff_val(&t, dim, 0) != 2 || tiff_val(&t, dim, 1) != 2))) return -1;
    int seen[3] = {0};
    for (int i = 0; i < 4; i++) {
        info->cfa[i] = ival(&t, pat, i);
        if (info->cfa[i] < 0 || info->cfa[i] > 2) return -1;
        seen[info->cfa[i]]++;
    }
    if (seen[0] != 1 || seen[1] != 2 || seen[2] != 1) return -1;   // a Bayer pattern
    // tiles or strips
    Entry to = tag(&t, raw, 0x144), tc = tag(&t, raw, 0x145);
    if (to.found) {
        info->tile_w = ival(&t, tag(&t, raw, 0x142), 0);
        info->tile_h = ival(&t, tag(&t, raw, 0x143), 0);
    } else {
        to = tag(&t, raw, 0x111);
        tc = tag(&t, raw, 0x117);
        info->tile_w = info->raw_w;
        info->tile_h = tag(&t, raw, 0x116).found ? ival(&t, tag(&t, raw, 0x116), 0) : info->raw_h;
        if (info->tile_h > info->raw_h || info->tile_h <= 0) info->tile_h = info->raw_h;
    }
    if (!to.found || !tc.found || to.count != tc.count || info->tile_w <= 0 || info->tile_h <= 0) return -1;
    int across = (info->raw_w + info->tile_w - 1) / info->tile_w, down = (info->raw_h + info->tile_h - 1) / info->tile_h;
    if ((uint64_t)across * down != to.count) return -1;
    info->ntiles = (int)to.count;
    info->tile_off_pos = to.pos;
    info->tile_off_type = to.type;
    info->tile_cnt_pos = tc.pos;
    info->tile_cnt_type = tc.type;
    info->big_endian = !t.le;
    // levels (in the raw IFD; per 2x2 position when BlackLevelRepeatDim is 2x2)
    Entry bl = tag(&t, raw, 0xC61A), blr = tag(&t, raw, 0xC619);
    int br = blr.found ? ival(&t, blr, 0) : 1, bc = blr.found ? ival(&t, blr, 1) : 1;
    for (int i = 0; i < 4; i++) {
        int k = br == 2 && bc == 2 ? i : br == 1 && bc == 2 ? (i & 1) : br == 2 && bc == 1 ? (i >> 1) : 0;
        info->black[i] = bl.found ? (float)tiff_val(&t, bl, (uint32_t)k) : 0;
    }
    Entry dh = tag(&t, raw, 0xC61B), dv = tag(&t, raw, 0xC61C);
    if (dh.found) { info->delta_h[0] = dh.type; info->delta_h[1] = dh.count; info->delta_h[2] = dh.pos; }
    if (dv.found) { info->delta_v[0] = dv.type; info->delta_v[1] = dv.count; info->delta_v[2] = dv.pos; }
    Entry wl = tag(&t, raw, 0xC61D);
    info->white = wl.found ? (float)tiff_val(&t, wl, 0) : (float)((1 << (info->bps > 16 ? 16 : info->bps)) - 1);
    Entry lt = tag(&t, raw, 0xC618);
    if (lt.found && lt.type == 3 && lt.count >= 2) {
        info->lin = data + lt.pos;
        info->lin_n = (int)lt.count;
    }
    // active area and default crop
    Entry aa = tag(&t, raw, 0xC68D);
    info->area[0] = aa.found ? ival(&t, aa, 0) : 0;
    info->area[1] = aa.found ? ival(&t, aa, 1) : 0;
    info->area[2] = aa.found ? ival(&t, aa, 2) : info->raw_h;
    info->area[3] = aa.found ? ival(&t, aa, 3) : info->raw_w;
    int aw = info->area[3] - info->area[1], ah = info->area[2] - info->area[0];
    if (info->area[0] < 0 || info->area[1] < 0 || info->area[2] > info->raw_h || info->area[3] > info->raw_w || aw < 8 || ah < 8)
        return -1;
    Entry co = tag(&t, raw, 0xC61F), cs = tag(&t, raw, 0xC620);
    info->crop[0] = co.found ? ival(&t, co, 0) : 0;
    info->crop[1] = co.found ? ival(&t, co, 1) : 0;
    info->crop[2] = cs.found ? ival(&t, cs, 0) : aw;
    info->crop[3] = cs.found ? ival(&t, cs, 1) : ah;
    if (info->crop[0] < 0 || info->crop[1] < 0 || info->crop[2] < 1 || info->crop[3] < 1 || info->crop[0] + info->crop[2] > aw ||
        info->crop[1] + info->crop[3] > ah)
        return -1;
    info->width = info->crop[2];
    info->height = info->crop[3];
    // colour: white balance, the colour matrix of D65 (else the first one), exposure, orientation
    Entry n = tag(&t, ifd0, 0xC628);
    for (int c = 0; c < 3; c++) info->neutral[c] = n.found && n.count == 3 && tiff_val(&t, n, (uint32_t)c) > 0 ? (float)tiff_val(&t, n, (uint32_t)c) : 1;
    Entry cm1 = tag(&t, ifd0, 0xC621), cm2 = tag(&t, ifd0, 0xC622);
    Entry cm = cm2.found && cm2.count == 9 && tiff_val(&t, tag(&t, ifd0, 0xC65B), 0) == 21 ? cm2 : cm1;
    if (!cm.found || cm.count != 9) return -1;
    for (int i = 0; i < 9; i++) info->cam_xyz[i] = (float)tiff_val(&t, cm, (uint32_t)i);
    info->exposure = (float)tiff_val(&t, tag(&t, ifd0, 0xC62A), 0);
    int o = ival(&t, tag(&t, ifd0, 0x112), 0);
    info->orientation = o >= 1 && o <= 8 ? o : 1;
    return 0;
}

// ---------------------------------------------------------------------------
// lossless JPEG (T.81 process 14): ndng_ljpeg_info, ndng_ljpeg_decode. Nothing of the DNG in it:
// a DICOM picture's (nitrodicom) is decoded with it too.

#define FAST_BITS 11
typedef struct {
    int32_t fast[1 << FAST_BITS];   // (difference << 8 | bits used) when the code and its extra bits fit, 0: not
    uint16_t code[1 << FAST_BITS];  // else (code length << 8 | value) when the code fits, 0: longer
    int maxcode[18], valptr[17], mincode[17];
    uint8_t vals[256];
} Huff;

typedef struct {
    const uint8_t *p, *end;
    uint64_t buf;
    int bits;
} BitIn;

static inline void bit_fill(BitIn *b) {
    if (b->end - b->p >= 8) {   // 8 bytes without an 0xFF among them: as many as fit at once
        uint64_t w;
        memcpy(&w, b->p, 8);
        w = ~__builtin_bswap64(w);   // (an 0xFF byte is a zero byte here)
        if (!((w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull)) {
            int n = (63 - b->bits) >> 3;
            b->buf |= (~w >> (64 - 8 * n)) << (64 - 8 * n - b->bits);
            b->p += n;
            b->bits += 8 * n;
            return;
        }
    }
    while (b->bits <= 56) {
        uint32_t byte = 0;
        if (b->p < b->end) {
            byte = *b->p;
            if (byte == 0xFF) {
                if (b->p + 1 < b->end && b->p[1] == 0) b->p += 2;   // stuffed zero
                else byte = 0;                                       // a marker: zeros from here on
                if (byte) {
                    b->buf |= (uint64_t)byte << (56 - b->bits);
                    b->bits += 8;
                    continue;
                }
            } else {
                b->p++;
            }
        }
        b->buf |= (uint64_t)byte << (56 - b->bits);
        b->bits += 8;
    }
}

static inline uint32_t bit_peek(BitIn *b, int n) { return (uint32_t)(b->buf >> (64 - n)); }
static inline void bit_skip(BitIn *b, int n) {
    b->buf <<= n;
    b->bits -= n;
}

static int build_huff(Huff *h, const uint8_t *counts, const uint8_t *vals, int total) {
    memset(h, 0, sizeof *h);
    int code = 0, k = 0;
    for (int len = 1; len <= 16; len++) {
        h->valptr[len] = k;
        h->mincode[len] = code;
        for (int i = 0; i < counts[len - 1]; i++) {
            if (k >= total || code >= 1 << len) return -1;   // (more codes than fit in len bits: damaged)
            h->vals[k] = vals[k];
            int sz = vals[k] < 16 ? vals[k] : 0, used = len + sz;
            if (len <= FAST_BITS) {   // every continuation of the code: its difference decoded if it fits
                int shift = FAST_BITS - len;
                for (int f = 0; f < 1 << shift; f++) h->code[(code << shift) | f] = (uint16_t)(len << 8 | vals[k]);
            }
            if (used <= FAST_BITS) {
                int shift = FAST_BITS - len;
                for (int f = 0; f < 1 << shift; f++) {
                    int extra = sz ? f >> (shift - sz) : 0;
                    int diff = vals[k] == 0 ? 0 : vals[k] >= 16 ? 32768 : extra < (1 << (sz - 1)) ? extra - (1 << sz) + 1 : extra;
                    h->fast[(code << shift) | f] = (int32_t)((uint32_t)diff << 8 | (uint32_t)used);
                }
            }
            k++;
            code++;
        }
        h->maxcode[len] = counts[len - 1] ? code - 1 : -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;
    return 0;
}

static inline int huff_decode(BitIn *b, const Huff *h) {   // the difference of one sample
    if (b->bits < 32) bit_fill(b);
    int32_t f = h->fast[bit_peek(b, FAST_BITS)];
    if (f) {
        bit_skip(b, f & 255);
        return f >> 8;
    }
    int s, len;
    uint16_t g = h->code[bit_peek(b, FAST_BITS)];
    if (g) {
        len = g >> 8;
        s = g & 255;
    } else {
        len = FAST_BITS + 1;
        int code = (int)bit_peek(b, len);
        while (len < 16 && (h->maxcode[len] < 0 || code > h->maxcode[len])) {
            len++;
            code = (int)bit_peek(b, len);
        }
        if (h->maxcode[len] < 0 || code > h->maxcode[len]) return 0;
        s = h->vals[h->valptr[len] + code - h->mincode[len]];
    }
    bit_skip(b, len);
    if (s == 0) return 0;
    if (s >= 16) return 32768;
    int v = (int)bit_peek(b, s);
    bit_skip(b, s);
    return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
}

// ---------------------------------------------------------------------------
// a long lossless JPEG scan decoded in parallel: Huffman codes resynchronise by themselves, so the
// scan is cut into parts decoded at once from a guessed start; where the code boundaries of a part
// meet the real ones of the part before it, the rest of it is right. (One Huffman table, no restarts.)

static inline uint64_t load_be64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return v;
#else
    return __builtin_bswap64(v);
#endif
}

// The difference coded at bit *pos of u (ulen bytes without stuffing, then zeros: reads beyond give
// zeros, as at the end of a scan). An invalid code skips one bit (only a wrong guess meets one).
static inline int udiff(const uint8_t *u, size_t ulen, uint64_t *pos, const Huff *h) {
    size_t q = (size_t)(*pos >> 3);
    uint64_t w = load_be64(u + (q < ulen ? q : ulen)) << (*pos & 7);   // (at least 57 bits)
    int32_t f = h->fast[w >> (64 - FAST_BITS)];
    if (f) {
        *pos += f & 255;
        return f >> 8;
    }
    int s, len;
    uint16_t g = h->code[w >> (64 - FAST_BITS)];
    if (g) {
        len = g >> 8;
        s = g & 255;
    } else {
        len = FAST_BITS + 1;
        int code = (int)(w >> (64 - len));
        while (len < 16 && (h->maxcode[len] < 0 || code > h->maxcode[len])) {
            len++;
            code = (int)(w >> (64 - len));
        }
        if (h->maxcode[len] < 0 || code > h->maxcode[len]) {
            *pos += 1;
            return 0;
        }
        s = h->vals[h->valptr[len] + code - h->mincode[len]];
    }
    if (s >= 16) {
        *pos += len;
        return 32768;
    }
    *pos += len + s;
    if (!s) return 0;
    int v = (int)((w << len) >> (64 - s));
    return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
}

// Lossless JPEG's predictors (ra: the sample on the left, rb the one above, rcc above left).
static inline int predict(int pred, int ra, int rb, int rcc) {
    switch (pred) {
    case 1: return ra;
    case 2: return rb;
    case 3: return rcc;
    case 4: return ra + rb - rcc;
    case 5: return ra + ((rb - rcc) >> 1);
    case 6: return rb + ((ra - rcc) >> 1);
    default: return (ra + rb) >> 1;
    }
}

// The entropy-coded data at d (up to its first marker) without the stuffed zero bytes, in a new
// buffer followed by 16 zero bytes; *ulen: its length. In parallel, by 1 MB pieces.
static uint8_t *unstuff(const uint8_t *d, size_t n, size_t *ulen) {
    const size_t PS = 1 << 20;
    size_t np = (n + PS - 1) / PS;
    size_t *drops = calloc(np + 1, sizeof(size_t)), *marker = malloc(np * sizeof(size_t));
    uint8_t *u = NULL;
    if (!drops || !marker) goto done;
    size_t *pd = drops, *pm = marker;
    // per piece: the FF bytes whose next byte lies in it: stuffing (FF 00) or the marker that ends the data
    nitro_parallel(np, ^(size_t k) {
        size_t a = k * PS, b = MIN(n, a + PS), i = a ? a - 1 : 0, lim = b == n ? n : b - 1, cnt = 0, mk = SIZE_MAX;
        while (i < lim) {
            const uint8_t *f = memchr(d + i, 0xFF, lim - i);
            if (!f) break;
            i = (size_t)(f - d);
            if (i + 1 < n && d[i + 1] == 0) {
                cnt++;
                i += 2;
            } else {
                mk = i;
                break;
            }
        }
        pd[k + 1] = cnt;
        pm[k] = mk;
    });
    size_t end = n;
    for (size_t k = 0; k < np; k++) {
        drops[k + 1] += drops[k];   // dropped bytes before piece k + 1
        if (marker[k] != SIZE_MAX) {
            end = marker[k];
            break;
        }
    }
    size_t kend = MIN(np, end / PS + 1);
    *ulen = end - drops[kend];
    u = malloc(*ulen + 16);
    if (!u) goto done;
    memset(u + *ulen, 0, 16);
    uint8_t *pu = u;
    nitro_parallel(kend, ^(size_t k) {
        size_t a = k * PS, lim = MIN(a + PS, end), i = a;
        if (a >= end) return;
        uint8_t *o = pu + a - pd[k];
        if (a > 0 && d[a - 1] == 0xFF && d[a] == 0) i++;   // (its FF ended the piece before)
        while (i < lim) {
            const uint8_t *f = memchr(d + i, 0xFF, lim - i);
            size_t j = f ? (size_t)(f - d) + 1 : lim;
            memcpy(o, d + i, j - i);
            o += j - i;
            i = j;
            if (f && i < lim && d[i] == 0) i++;
        }
    });
done:
    free(drops);
    free(marker);
    return u;
}

#define SYNC_N 256
typedef struct {
    uint64_t pos[SYNC_N];   // where its first (guessed) codes start
    uint64_t end;           // where the first code after it starts
    size_t count, npos;     // codes decoded in it, positions kept
    size_t sync, bridge;    // its first right code; codes from the end of the part before up to it
    uint64_t start;         // the real code run of the part: from here (the end of the part before) ...
    size_t off, n;          // ... n codes, the samples at off
    uint16_t *diff;         // the differences decoded in step 1
    size_t cap;
} Part;

// From p, the real start of part c, up to its first right code: *j its index, *br the codes up
// to it. Returns -1 if none of its first codes is met.
static int resync(const Part *c, uint64_t p, const uint8_t *u, size_t ulen, const Huff *hf, size_t *j, size_t *br) {
    size_t k = 0, b = 0;
    for (;;) {
        while (k < c->npos && c->pos[k] < p) k++;
        if (k == c->npos) return -1;
        if (c->pos[k] == p) break;
        udiff(u, ulen, &p, hf);
        b++;
    }
    *j = k;
    *br = b;
    return 0;
}

// Decodes the scan at d (n bytes) into out (w x nc samples per row, h rows; the predictor's
// initial value, point transform pt) in parallel; *nparts: the pieces it was cut into. Returns -1 if it
// cannot (the caller decodes it serially).
static int scan_parallel(const uint8_t *d, size_t n, const Huff *hf, uint16_t *out, int w, int h, int nc, int pred,
                         int initial, int pt, size_t *nparts) {
    size_t total = (size_t)w * nc * h, L = (size_t)w * nc, ulen = 0;
    uint8_t *u = unstuff(d, n, &ulen);
    if (!u) return -1;
    uint64_t nbits = (uint64_t)ulen * 8;
    size_t K = MAX(1, MIN(512, ulen / (128 << 10)));
    Part *parts = calloc(K, sizeof(Part));
    if (!parts) {
        free(u);
        return -1;
    }
    Part *pp = parts;
    // 1. each part from a guessed start: its differences, where its first codes start
    _Atomic int failed = 0, *pfailed = &failed;
    nitro_parallel(K, ^(size_t k) {
        Part *c = &pp[k];
        uint64_t p = nbits * k / K, end = nbits * (k + 1) / K;
        size_t cnt = 0, cap = (size_t)(end - p) / 8 + 64;   // (grows when needed)
        uint16_t *df = malloc(cap * 2);
        while (df && p < end) {
            if (cnt < SYNC_N) c->pos[cnt] = p;
            if (cnt == cap) {
                uint16_t *more = realloc(df, cap * 4);
                if (!more) {
                    free(df);
                    df = NULL;
                    break;
                }
                df = more;
                cap *= 2;
            }
            df[cnt++] = (uint16_t)udiff(u, ulen, &p, hf);
        }
        if (!df) atomic_store(pfailed, 1);
        c->diff = df;
        c->npos = MIN(cnt, SYNC_N);
        c->count = cnt;
        c->end = p;
    });
    if (atomic_load(&failed)) {
        for (size_t k = 0; k < K; k++) free(parts[k].diff);
        free(parts);
        free(u);
        return -1;
    }
    // 2. from the end of the part before (right, once that part met the real codes) up to one of
    // its first codes
    if (K > 1) nitro_parallel(K - 1, ^(size_t i) {
        Part *c = &pp[i + 1];
        if (resync(c, pp[i].end, u, ulen, hf, &c->sync, &c->bridge)) c->sync = SIZE_MAX;
    });
    // the real code runs in order; a part that did not meet the real codes (rare: long runs of the
    // same short codes) is decoded once more from its real start, the next one then resynchronised
    uint64_t start = 0, guessed_end = 0;   // (step 2 started part k at the guessed end of part k - 1)
    size_t off = 0;
    for (size_t k = 0; k < K; k++) {
        Part *c = &parts[k];
        uint64_t end = c->end;
        if (k == 0) {
            c->n = c->count;
        } else if (start != guessed_end && resync(c, start, u, ulen, hf, &c->sync, &c->bridge)) {
            c->sync = SIZE_MAX;
        }
        guessed_end = c->end;
        if (k > 0 && c->sync != SIZE_MAX) {
            c->n = c->bridge + c->count - c->sync;
        } else if (k > 0) {
            uint64_t p = start, lim = nbits * (k + 1) / K;
            size_t cnt = 0;
            while (p < lim) {
                udiff(u, ulen, &p, hf);
                cnt++;
            }
            c->n = cnt;
            end = p;
        }
        c->start = start;
        c->off = off;
        off += c->n;
        start = end;
    }
    if (off < total) parts[K - 1].n += total - off;   // (a short scan: the zeros after it, as when serial)
    // 3. the differences in place: the codes up to the first right one decoded again, the rest
    // copied (a part decoded again: all of it)
    nitro_parallel(K, ^(size_t k) {
        Part *c = &pp[k];
        if (c->off >= total) return;
        size_t m = MIN(c->n, total - c->off), i = 0;
        uint64_t p = c->start;
        uint16_t *o = out + c->off;
        if (k == 0 || c->sync != SIZE_MAX) {
            size_t br = k ? c->bridge : 0;
            for (; i < MIN(br, m); i++) o[i] = (uint16_t)udiff(u, ulen, &p, hf);
            size_t cp = MIN(c->count - (k ? c->sync : 0), m - i);
            memcpy(o + i, c->diff + (k ? c->sync : 0), cp * 2);
            i += cp;
            p = c->end;
        }
        for (; i < m; i++) o[i] = (uint16_t)udiff(u, ulen, &p, hf);   // (a short scan: the zeros after it)
    });
    for (size_t k = 0; k < K; k++) free(parts[k].diff);
    free(parts);
    free(u);
    // 4. the samples: predictor 1 (left neighbour) row by row in parallel once the first column is
    // known; the others need the row above: a wavefront (a block of a row once the row above has
    // finished it)
    int wave = pred != 1 && h > 1;
    _Atomic int *progress = wave ? calloc((size_t)h, sizeof(_Atomic int)) : NULL;
    if (wave && !progress) return -1;   // (the caller decodes it serially)
    if (!wave) {
        for (int y = 0; y < h; y++)
            for (int c = 0; c < nc; c++) out[y * L + c] = (uint16_t)(out[y * L + c] + (y ? out[(y - 1) * L + c] : initial));
        size_t groups = ((size_t)h + 15) / 16;
        nitro_parallel(groups, ^(size_t g) {
            for (size_t y = g * 16; y < MIN((size_t)h, g * 16 + 16); y++) {
                uint16_t *r = out + y * L;
                for (size_t i = (size_t)nc; i < L; i++) r[i] = (uint16_t)(r[i] + r[i - nc]);
            }
        });
    } else {
        for (int c = 0; c < nc; c++) out[c] = (uint16_t)(out[c] + initial);   // the first row: predictor 1
        for (size_t i = (size_t)nc; i < L; i++) out[i] = (uint16_t)(out[i] + out[i - nc]);
        const size_t BS = 512;
        int nb = (int)((L + BS - 1) / BS);
        progress[0] = nb;
        _Atomic int next = 1, *pnext = &next, *pprog = progress;
        nitro_parallel((size_t)MIN(nitro_ncpu(), h - 1), ^(size_t worker) {
            (void)worker;
            for (;;) {
                int y = atomic_fetch_add(pnext, 1);
                if (y >= h) break;
                uint16_t *cur = out + y * L;
                const uint16_t *prev = cur - L;
                for (int b = 0; b < nb; b++) {
                    while (atomic_load_explicit(&pprog[y - 1], memory_order_acquire) <= b) nitro_yield();
                    size_t i0 = b ? b * BS : (size_t)nc, i1 = MIN(L, (size_t)(b + 1) * BS);
                    if (!b)
                        for (int c = 0; c < nc; c++) cur[c] = (uint16_t)(cur[c] + prev[c]);
                    #define ROW(P) for (size_t i = i0; i < i1; i++) \
                            cur[i] = (uint16_t)(predict(P, cur[i - nc], prev[i], prev[i - nc]) + cur[i]);
                    switch (pred) {   // (a loop per predictor: P is a constant in each)
                    case 2: ROW(2) break;
                    case 3: ROW(3) break;
                    case 4: ROW(4) break;
                    case 5: ROW(5) break;
                    case 6: ROW(6) break;
                    default: ROW(7) break;
                    }
                    #undef ROW
                    atomic_store_explicit(&pprog[y], b + 1, memory_order_release);
                }
            }
        });
        free((void *)progress);
    }
    if (pt)
        for (size_t i = 0; i < total; i++) out[i] = (uint16_t)(out[i] << pt);
    *nparts = K;
    return 0;
}

int ndng_ljpeg_info(const uint8_t *d, size_t n, int *w, int *h, int *nc, int *prec) {
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return -1;
    for (size_t p = 2; p + 4 <= n;) {
        if (d[p] != 0xFF) return -1;
        int m = d[p + 1];
        if (m == 0xFF) {
            p++;
            continue;
        }
        size_t l = (size_t)d[p + 2] << 8 | d[p + 3];
        if (l < 2 || p + 2 + l > n || m == 0xDA || m == 0xD9) return -1;
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {   // a frame header: SOF3 is the lossless one
            if (m != 0xC3 || l < 8) return -1;
            const uint8_t *s = d + p + 4;
            *prec = s[0];
            *h = s[1] << 8 | s[2];
            *w = s[3] << 8 | s[4];
            *nc = s[5];
            return *nc >= 1 && *nc <= 4 && *prec >= 2 && *prec <= 16 && *w > 0 && *h > 0 ? 0 : -1;
        }
        p += 2 + l;
    }
    return -1;
}

// ndng_ljpeg_decode; *parts: the pieces its scan was decoded in (in parallel), else 1
static int ljpeg_decode(const uint8_t *d, size_t n, uint16_t *out, int tw, int th, size_t ostride, int par, size_t *parts) {
    *parts = 1;
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return -1;
    Huff *huff = malloc(4 * sizeof(Huff));
    if (!huff) return -1;
    int have[4] = {0}, w = 0, h = 0, nc = 0, prec = 0, comp_id[4] = {0}, tbl[4] = {0}, pred = 1, pt = 0, ri = 0;
    size_t p = 2;
    int rc = -1;
    while (p + 4 <= n) {
        if (d[p] != 0xFF) goto out;
        int m = d[p + 1];
        if (m == 0xFF) {
            p++;
            continue;
        }
        size_t l = (size_t)d[p + 2] << 8 | d[p + 3];
        if (l < 2 || p + 2 + l > n) goto out;
        const uint8_t *s = d + p + 4;
        if (m == 0xC3) {   // SOF3
            if (l < 8) goto out;
            prec = s[0];
            h = s[1] << 8 | s[2];
            w = s[3] << 8 | s[4];
            nc = s[5];
            if (nc < 1 || nc > 4 || l < 8 + 3 * (size_t)nc) goto out;
            for (int c = 0; c < nc; c++) {
                comp_id[c] = s[6 + 3 * c];
                if (s[7 + 3 * c] != 0x11) goto out;   // (no subsampling)
            }
        } else if (m == 0xC4) {   // DHT
            size_t q = 0;
            while (q + 17 <= l - 2) {
                int cls = s[q] >> 4, id = s[q] & 15;
                int total = 0;
                for (int i = 0; i < 16; i++) total += s[q + 1 + i];
                if (cls != 0 || id > 3 || total > 256 || q + 17 + (size_t)total > l - 2) goto out;
                if (build_huff(&huff[id], s + q + 1, s + q + 17, total)) goto out;
                have[id] = 1;
                q += 17 + (size_t)total;
            }
        } else if (m == 0xDD) {   // DRI
            if (l < 4) goto out;
            ri = s[0] << 8 | s[1];
        } else if (m == 0xDA) {   // SOS: the scan
            if (l < 3) goto out;
            int ns = s[0];
            if (ns != nc || l < 6 + 2 * (size_t)ns) goto out;
            for (int c = 0; c < ns; c++) {
                if (s[1 + 2 * c] != comp_id[c]) goto out;
                tbl[c] = s[2 + 2 * c] >> 4;
                if (tbl[c] > 3 || !have[tbl[c]]) goto out;
            }
            pred = s[1 + 2 * ns];
            pt = s[3 + 2 * ns] & 15;
            if (pred < 1 || pred > 7 || prec < 2 || prec > 16 || w < 1 || h < 1) goto out;
            // the samples fill the tile row by row (a JPEG row may hold one or two raw rows; the
            // last strip may be shorter)
            if ((uint64_t)w * nc * h > (uint64_t)tw * th) goto out;
            // (NDNG_LJPEG_SIGNED: an encoder that predicted from the samples as signed numbers; with the top bit
            // of every sample flipped its arithmetic is the standard's, and its first prediction is 0)
            int initial = par & NDNG_LJPEG_SIGNED ? 0 : 1 << (prec - pt - 1);
            int one_table = 1;
            for (int c = 1; c < nc; c++) one_table &= tbl[c] == tbl[0];
            if ((par & NDNG_LJPEG_PARALLEL) && !ri && one_table && ostride == (size_t)tw && n - (p + 2 + l) >= (1 << 20) &&
                !scan_parallel(d + p + 2 + l, n - (p + 2 + l), &huff[tbl[0]], out, w, h, nc, pred, initial, pt, parts)) {
                rc = 0;
                goto out;
            }
            size_t rowlen = (size_t)w * nc;
            uint16_t *prev = calloc(rowlen, 2), *cur = calloc(rowlen, 2);
            if (!prev || !cur) {
                free(prev);
                free(cur);
                goto out;
            }
            BitIn b = {d + p + 2 + l, d + n, 0, 0};
            int mcus = 0, first_row = 1;
            size_t ox = 0, oy = 0;   // output position
            for (int y = 0; y < h; y++) {
                if (!ri) {   // (the usual case) without restarts: a loop per predictor
                    const Huff *hc[4] = {&huff[tbl[0]], &huff[tbl[1 % nc]], &huff[tbl[2 % nc]], &huff[tbl[3 % nc]]};
                    for (int c = 0; c < nc; c++) cur[c] = (uint16_t)((first_row ? initial : prev[c]) + huff_decode(&b, hc[c]));
                    #define ROW(P) for (size_t x = 1; x < (size_t)w; x++) \
                        for (int c = 0; c < nc; c++) { \
                            size_t i = x * nc + c; \
                            cur[i] = (uint16_t)(predict(P, cur[i - nc], prev[i], prev[i - nc]) + huff_decode(&b, hc[c])); \
                        }
                    switch (first_row ? 1 : pred) {   // (a loop per predictor: P is a constant in each)
                    case 1: ROW(1) break;
                    case 2: ROW(2) break;
                    case 3: ROW(3) break;
                    case 4: ROW(4) break;
                    case 5: ROW(5) break;
                    case 6: ROW(6) break;
                    default: ROW(7) break;
                    }
                    #undef ROW
                } else for (int x = 0; x < w; x++) {
                    if (ri && mcus == ri) {   // restart: realign to the marker, predictors reset
                        b.bits = 0;
                        b.buf = 0;
                        while (b.p + 1 < b.end && !(b.p[0] == 0xFF && b.p[1] >= 0xD0 && b.p[1] <= 0xD7)) b.p++;
                        if (b.p + 1 < b.end) b.p += 2;
                        mcus = 0;
                        first_row = 1;
                    }
                    for (int c = 0; c < nc; c++) {
                        int diff = huff_decode(&b, &huff[tbl[c]]);
                        size_t i = (size_t)x * nc + c;
                        int ra = x ? cur[i - nc] : 0, rb = prev[i], rcc = x ? prev[i - nc] : 0, px;
                        if (first_row) px = x ? ra : initial;
                        else if (x == 0) px = rb;
                        else px = predict(pred, ra, rb, rcc);
                        cur[i] = (uint16_t)(px + diff);
                    }
                    mcus++;
                }
                for (size_t i = 0; i < rowlen; i++) {
                    out[oy * ostride + ox] = (uint16_t)(cur[i] << pt);
                    if (++ox == (size_t)tw) {
                        ox = 0;
                        oy++;
                    }
                }
                uint16_t *t2 = prev;
                prev = cur;
                cur = t2;
                first_row = 0;
            }
            free(prev);
            free(cur);
            rc = 0;
            goto out;
        } else if (m == 0xD9) {
            break;
        }
        p += 2 + l;
    }
out:
    free(huff);
    return rc;
}

int ndng_ljpeg_decode(const uint8_t *d, size_t n, uint16_t *out, int tw, int th, size_t ostride, int par) {
    size_t parts;
    return ljpeg_decode(d, n, out, tw, th, ostride, par, &parts);
}

// ---------------------------------------------------------------------------
// the DNG's development, row by row: the samples of five rows around the current one normalised (black /
// white levels, white balance) and split into even and odd columns, so that the loops over a
// row run without branches (the compiler vectorizes them)

typedef struct {
    const uint16_t *raw;          // the raw image, its row length
    size_t rw;
    int ax, ay, aw, ah;           // the active area
    const uint16_t *lin;          // linearization table or NULL
    int lin_n;
    const float *bh, *bv;         // black level deltas per column / row of the active area
    float black[4], scale[4];     // per 2x2 position: (v - black) * scale
} Dev;

// a sample normalised: (v - black level - the column's and row's delta) * scale, in 0..1
static inline float norm1(float v, float black, float bh, float bv, float scale) {
    float f = (v - black - bh - bv) * scale;
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

static float edge_sample(const Dev *g, const uint16_t *src, int xx, float bv, int p) {   // mirrored inside the area
    if (xx < 0) xx = -xx;
    else if (xx >= g->aw) xx = 2 * g->aw - 2 - xx;
    int k = p + (xx & 1);
    unsigned v = src[xx];
    if (g->lin) v = g->lin[MIN(v, (unsigned)g->lin_n - 1)];
    return norm1((float)v, g->black[k], g->bh[xx], bv, g->scale[k]);
}

// Row yy of the active area (mirrored at its edges), columns x0, x0 + 1 ... normalised: x0 + 2i into
// e[i], x0 + 2i + 1 into o[i] (i < n). (Mirroring keeps the colour of a sample: an even distance.)
static void norm_row(const Dev *g, int yy, int x0, int n, float *e, float *o) {
    if (yy < 0) yy = -yy;
    else if (yy >= g->ah) yy = 2 * g->ah - 2 - yy;
    const uint16_t *src = g->raw + (size_t)(g->ay + yy) * g->rw + g->ax;
    const float *bh = g->bh;
    float bv = g->bv[yy];
    int p = (yy & 1) * 2;
    int lo = x0 >= 0 ? 0 : 1, hi = MAX(lo, MIN(n, (g->aw - 2 - x0) / 2 + 1));   // [lo, hi): inside the area
    for (int i = 0; i < n; i++) {   // the edges
        if (i == lo) i = hi;
        if (i >= n) break;
        e[i] = edge_sample(g, src, x0 + 2 * i, bv, p);
        o[i] = edge_sample(g, src, x0 + 2 * i + 1, bv, p);
    }
    int ke = p + (x0 & 1), ko = p + ((x0 + 1) & 1);
    float be = g->black[ke], bo = g->black[ko], se = g->scale[ke], so = g->scale[ko];
    const uint16_t *lin = g->lin;
    #define NORM(VE, VO) \
        for (int i = lo; i < hi; i++) { \
            int xe = x0 + 2 * i; \
            e[i] = norm1((float)(VE), be, bh[xe], bv, se); \
            o[i] = norm1((float)(VO), bo, bh[xe + 1], bv, so); \
        }
    if (!lin) {
        NORM(src[xe], src[xe + 1])
    } else {
        unsigned last = (unsigned)g->lin_n - 1;
        NORM(lin[MIN((unsigned)src[xe], last)], lin[MIN((unsigned)src[xe + 1], last)])
    }
    #undef NORM
}

// Malvar-He-Cutler at one pixel: x is the colour beside it in its row, y the one above / below
// (at green), or x its own colour and y the other one (at red / blue).
typedef struct {
    float x, g, y;
} Px;

static inline Px px_green(float v, float L, float R, float L2, float R2, float U, float D, float U2, float D2, float diag) {
    Px p = {(5 * v + 4 * (L + R) - diag - (L2 + R2) + 0.5f * (U2 + D2)) / 8, v,
            (5 * v + 4 * (U + D) - diag - (U2 + D2) + 0.5f * (L2 + R2)) / 8};
    return p;
}

static inline Px px_other(float v, float L, float R, float L2, float R2, float U, float D, float U2, float D2, float diag) {
    float cross = L + R + U + D, outer = L2 + R2 + U2 + D2;
    Px p = {v, (4 * v + 2 * cross - outer) / 8, (6 * v + 2 * diag - 1.5f * outer) / 8};
    return p;
}

// One row of n pairs of pixels: demosaiced, converted (m: camera to linear sRGB) and quantised to
// indices of the output curve: pixel 2k into ie[k], ie[n + k], ie[2n + k] (B, G, R), pixel 2k + 1
// into io. e / o [0..4] are the five rows around it (even / odd columns); pixel 2k is e[2][k + 1],
// pixel 2k + 1 is o[2][k + 1]. green_even: the even pixels are green; red_row: red is in this row.
static void develop_row(float *const e[5], float *const o[5], int n, int green_even, int red_row, const float m[9],
                        uint16_t *restrict ie, uint16_t *restrict io) {
    const float *e0 = e[0], *e1 = e[1], *e2 = e[2], *e3 = e[3], *e4 = e[4];
    const float *o0 = o[0], *o1 = o[1], *o2 = o[2], *o3 = o[3], *o4 = o[4];
    float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7], m8 = m[8];
    #define EVEN(K) K(e2[k + 1], o2[k], o2[k + 1], e2[k], e2[k + 2], e1[k + 1], e3[k + 1], e0[k + 1], e4[k + 1], \
                      o1[k] + o1[k + 1] + o3[k] + o3[k + 1])
    #define ODD(K) K(o2[k + 1], e2[k + 1], e2[k + 2], o2[k], o2[k + 2], o1[k + 1], o3[k + 1], o0[k + 1], o4[k + 1], \
                     e1[k + 1] + e1[k + 2] + e3[k + 1] + e3[k + 2])
    #define Q(X) (!((X) > 0) ? 0 : (X) >= 2 ? 8192 : (int)((X) * 4096))   // (NaN: 0)
    #define STORE_PX(P, I) { \
        float r = red_row ? P.x : P.y, g = P.g, b = red_row ? P.y : P.x; \
        float R = m0 * r + m1 * g + m2 * b; \
        float G = m3 * r + m4 * g + m5 * b; \
        float B = m6 * r + m7 * g + m8 * b; \
        I[k] = (uint16_t)Q(B); \
        I[n + k] = (uint16_t)Q(G); \
        I[2 * n + k] = (uint16_t)Q(R); }
    if (green_even)
        for (int k = 0; k < n; k++) {
            Px pe = EVEN(px_green), po = ODD(px_other);
            STORE_PX(pe, ie) STORE_PX(po, io)
        }
    else
        for (int k = 0; k < n; k++) {
            Px pe = EVEN(px_other), po = ODD(px_green);
            STORE_PX(pe, ie) STORE_PX(po, io)
        }
    #undef EVEN
    #undef ODD
    #undef Q
    #undef STORE_PX
}

// ---------------------------------------------------------------------------
// Panasonic's raw format 4, as dcraw reads it: the data in blocks of 0x4000 bytes (their last 0x2008 bytes
// first), each 16-byte group of a block one 128-bit number read from its top bit down, 14 samples to a
// group: per even / odd column a 12-bit start, then 8-bit steps at a scale that every third sample sets.

typedef struct {
    const uint8_t *d;    // the raw data, its length
    size_t n;
    size_t next;         // the block to load next
    uint32_t vbits;      // the bits of the loaded block not read yet (0: none, load the next)
    uint8_t buf[0x4001];
} Pana;

static void pana_copy(const Pana *p, uint8_t *dst, size_t off, size_t cnt) {   // zeros past the data
    size_t k = off < p->n ? MIN(cnt, p->n - off) : 0;
    memcpy(dst, p->d + off, k);
    memset(dst + k, 0, cnt - k);
}

static void pana_load(Pana *p) {
    size_t o = p->next++ * 0x4000;
    pana_copy(p, p->buf + 0x2008, o, 0x4000 - 0x2008);
    pana_copy(p, p->buf, o + 0x4000 - 0x2008, 0x2008);
}

static inline unsigned pana_bits(Pana *p, int nbits) {
    if (!p->vbits) pana_load(p);
    p->vbits = (p->vbits - (uint32_t)nbits) & 0x1ffff;
    unsigned byte = p->vbits >> 3 ^ 0x3ff0;
    return (p->buf[byte] | p->buf[byte + 1] << 8) >> (p->vbits & 7) & ((1u << nbits) - 1);
}

static void pana_seek(Pana *p, uint64_t bit) {   // (bits from the data's start)
    p->next = (size_t)(bit >> 17);
    p->vbits = 0;
    if (bit & 0x1ffff) {
        pana_load(p);
        p->vbits = 0x20000 - (uint32_t)(bit & 0x1ffff);
    }
}

static void pana_row(Pana *p, uint16_t *out, int w) {
    int pred[2] = {0, 0}, nonz[2] = {0, 0}, sh = 0;
    for (int col = 0; col < w; col++) {
        int i = col % 14, k = i & 1;
        if (!i) pred[0] = pred[1] = nonz[0] = nonz[1] = 0;
        if (i % 3 == 2) sh = 4 >> (3 - pana_bits(p, 2));
        if (nonz[k]) {
            int j = (int)pana_bits(p, 8);
            if (j) {
                if ((pred[k] -= 0x80 << sh) < 0 || sh == 4) pred[k] &= (1 << sh) - 1;
                pred[k] += j << sh;
            }
        } else if ((nonz[k] = (int)pana_bits(p, 8)) || i > 11) {
            pred[k] = nonz[k] << 4 | (int)pana_bits(p, 4);
        }
        out[col] = (uint16_t)pred[k];
    }
}

#define PANA_BAND 64   // formats 4 - 7: rows decoded together

// The bytes of the data a format 4 / 5 file needs for `need` bytes of its stream (a block's first part is at its end).
static uint64_t pana_rotated_end(uint64_t need) {
    uint64_t last = need ? (need - 1) / 0x4000 * 0x4000 : 0, rest = need - last;
    return last + (rest <= 0x2008 ? 0x4000 - 0x2008 + rest : 0x4000);
}

// Format 4: the raw samples (raw_w x raw_h) into raw. A row of whole groups is 16 bytes per 14 samples: bands of
// rows are decoded in parallel (any other row's length depends on its samples: one after the other).
// Returns 1 if the data is cut off (the samples it does not reach: 0), else 0; -1: out of memory.
static int pana4_decode(const uint8_t *data, size_t len, const ndng_info *in, uint16_t *raw, int nthreads) {
    int w = in->raw_w, h = in->raw_h, band = w % 14 ? h : PANA_BAND, nb = (h + band - 1) / band;
    uint64_t row_bits = (uint64_t)(w / 14) * 128, end = 0, *pend = &end;
    _Atomic int failed = 0;
    _Atomic int *pf = &failed;
    nitro_parallel_n((size_t)nb, nthreads, ^(size_t b) {
        Pana *p = malloc(sizeof *p);
        if (!p) {
            atomic_store(pf, 1);
            return;
        }
        p->d = data + in->raw_off;
        p->n = len - in->raw_off;
        int y = (int)b * band, y1 = MIN(h, y + band);
        pana_seek(p, (uint64_t)y * row_bits);
        for (; y < y1; y++) pana_row(p, raw + (size_t)y * w, w);
        if (y1 == h) *pend = ((uint64_t)p->next << 17) - p->vbits;   // where the data ends (bits)
        free(p);
    });
    if (atomic_load(&failed)) return -1;
    // The camera writes its sensor's defective pixels as 0 (in every picture the same few hundred): each
    // gets the mean of the samples of its colour around it (5 x 5) that are not 0, as dcraw does. Marked
    // first (the top bit), so that all of them see the samples as decoded; where the data is cut off they
    // stay 0.
    int ay = in->area[0], ax = in->area[1], ah = in->area[2] - ay, aw = in->area[3] - ax, nbz = (ah + 63) / 64;
    const int *cfa = in->cfa;
    nitro_parallel_n((size_t)nbz, nthreads, ^(size_t b) {
        for (int y = (int)b * 64, y1 = MIN(ah, y + 64); y < y1; y++) {
            uint16_t *row = raw + (size_t)(ay + y) * w + ax;
            for (int x = 0; x < aw; x++) {
                if (row[x]) continue;
                int c = cfa[(y & 1) * 2 + (x & 1)], n = 0, sum = 0;
                for (int yy = MAX(y - 2, -ay); yy <= y + 2 && ay + yy < h; yy++)
                    for (int xx = MAX(x - 2, -ax); xx <= x + 2 && ax + xx < w; xx++) {
                        unsigned v = raw[(size_t)(ay + yy) * w + ax + xx];
                        if (v && !(v & 0x8000) && cfa[(yy & 1) * 2 + (xx & 1)] == c) n++, sum += (int)v;
                    }
                row[x] = (uint16_t)(0x8000 | (n ? sum / n : 0));
            }
        }
    });
    nitro_parallel_n((size_t)nbz, nthreads, ^(size_t b) {
        for (int y = (int)b * 64, y1 = MIN(ah, y + 64); y < y1; y++) {
            uint16_t *row = raw + (size_t)(ay + y) * w + ax;
            for (int x = 0; x < aw; x++) row[x] &= 0x7fff;
        }
    });
    return len - in->raw_off < pana_rotated_end((end + 7) / 8);
}

static inline uint64_t pana_le64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap64(v);
#endif
    return v;
}

static inline unsigned pana_bits128(uint64_t lo, uint64_t hi, int at, int n) {   // bits at .. at + n - 1 of hi:lo
    uint64_t v = at >= 64 ? hi >> (at - 64) : at ? lo >> at | hi << (64 - at) : lo;
    return (unsigned)(v & ((1u << n) - 1));
}

// Formats 5 - 7: packets of 16 bytes, a fixed number of samples in each, the rows of whole packets.
// 5: the data in blocks of 0x4000 bytes as format 4's; 128 / bps samples in a packet from its lowest bit up.
// 7: the packets one after the other, nine 14-bit samples each from the lowest bit up.
// 6: the packets one after the other, a packet read from its top bit down as format 4's group: per even / odd
//    column a start (14 / 12 bits), then steps (10 / 8 bits) at a scale every third sample sets: 11 / 14
//    samples; each 15 less.
static void pana_packet(const uint8_t *d, size_t n, int rotated, uint64_t p, uint8_t q[16]) {
    uint64_t o = p * 16;
    int split = 0;
    if (rotated) {   // logical byte L of a block is (L + 0x1ff8) & 0x3fff of it: the packet at 0x2000 is split
        uint64_t L = o & 0x3fff, b = o - L;
        split = L == 0x2000;
        o = b + ((L + 0x1ff8) & 0x3fff);
    }
    for (int part = 0; part <= split; part++) {
        uint64_t at = split && part ? o - 0x3ff8 : o;
        size_t cnt = split ? 8 : 16, k = at < n ? (size_t)MIN((uint64_t)cnt, n - at) : 0;
        memcpy(q + 8 * part, d + at, k);
        memset(q + 8 * part + k, 0, cnt - k);
    }
}

static void pana6_packet(const uint8_t *q, int bps, uint16_t *out) {
    uint64_t lo = pana_le64(q), hi = pana_le64(q + 8);
    int big = bps == 14, np = big ? 11 : 14, at = 128;
    unsigned zero = big ? 0x200 : 0x80, cmp = big ? 0x2000 : 0x800, top = big ? 0xffff : 0x3fff, mask = (1u << bps) - 1;
    unsigned first[2] = {0, 0}, last[2] = {0, 0}, mul = 0, base = 0;
    for (int i = 0; i < np; i++) {
        if (i % 3 == 2) {
            unsigned sh = pana_bits128(lo, hi, at -= 2, 2);
            sh += sh == 3;
            base = zero << sh;
            mul = 1u << sh;
        }
        int k = i & 1, nb = i < 2 ? bps : bps - 4;
        unsigned e = pana_bits128(lo, hi, at -= nb, nb);
        if (first[k]) {
            e = e * mul & 0xffff;
            if (base < cmp && last[k] > base) e = (e + last[k] - base) & 0xffff;
            last[k] = e;
        } else {
            first[k] = e;
            if (e) last[k] = e;
            else e = last[k];
        }
        int v = (int)e - 15;
        out[i] = (uint16_t)(v < 0 ? 0 : (unsigned)v <= top ? (unsigned)v : mask);
    }
}

static int pana_packets(const uint8_t *data, size_t len, const ndng_info *in, uint16_t *raw, int nthreads) {
    const uint8_t *d = data + in->raw_off;
    size_t n = len - in->raw_off;
    int fmt = in->pana_fmt, bps = in->bps, w = in->raw_w, h = in->raw_h, rotated = fmt == 5;
    int np = fmt == 6 ? (bps == 14 ? 11 : 14) : 128 / bps;
    uint64_t per_row = (uint64_t)(w / np);
    nitro_parallel_n((size_t)(h + PANA_BAND - 1) / PANA_BAND, nthreads, ^(size_t b) {
        uint8_t q[16];
        for (int y = (int)b * PANA_BAND, y1 = MIN(h, y + PANA_BAND); y < y1; y++) {
            uint16_t *o = raw + (size_t)y * w;
            for (uint64_t k = 0, p = (uint64_t)y * per_row; k < per_row; k++, p++, o += np) {
                pana_packet(d, n, rotated, p, q);
                if (fmt == 6) {
                    pana6_packet(q, bps, o);
                } else {
                    uint64_t lo = pana_le64(q), hi = pana_le64(q + 8);
                    for (int i = 0; i < np; i++) o[i] = (uint16_t)pana_bits128(lo, hi, i * bps, bps);
                }
            }
        }
    });
    uint64_t need = (uint64_t)h * per_row * 16;
    return n < (rotated ? pana_rotated_end(need) : need);
}

// Format 8 (the cameras since 2022): strips (tags 0x42 - 0x48), each a stream of 2 x 2 blocks, the blocks of a
// row one after the other. A block's samples (the left column's top and bottom, then the right column's) are
// each the sample at its place in the block before plus a difference, coded as JPEG's: a code of the table
// (tag 0x40) gives its number of bits; a row of blocks starts from the row above's first block. Every byte's
// bits are read from its lowest one.

// The bits of a strip, from the top bit of acc (left of them).
typedef struct {
    const uint8_t *s;
    size_t n, at;   // the strip's bytes, the next one to load
    uint64_t acc;
    int left;
} Pana8Bits;

static inline void pana8_refill(Pana8Bits *b) {   // to 56 .. 63 bits (zeros past the strip)
    uint64_t v = 0;
    if (b->at + 8 <= b->n) {
        v = pana_le64(b->s + b->at);
    } else if (b->at < b->n) {
        uint8_t q[8] = {0};
        memcpy(q, b->s + b->at, b->n - b->at);
        v = pana_le64(q);
    }
    b->acc |= __builtin_bitreverse64(v) >> b->left;
    b->at += (size_t)((63 - b->left) >> 3);   // the whole bytes that fit
    b->left |= 56;
}

// The combined table: the next PANA8_FAST bits -> a sample's difference and the bits its code and the difference
// take, where they fit (else 0: from the code table). One lookup instead of two steps that wait for each other:
// a third faster (GH6, S5 II, S1R II). 14 bits (64 KB): 90 - 100 % of the samples fit, at most 9 % slower than
// the best size on any camera; 12 bits (16 KB, in the L1 cache) are up to 8 % faster on the S9 and S1R II (95 %
// fit) but 35 - 60 % slower on the GH6, G9 II and GH7 (60 - 88 %); 15 bits fit no more samples than 14.
#define PANA8_FAST 14
typedef struct {
    int16_t diff;
    uint8_t bits, pad;
} Pana8Fast;

static void pana8_fast(const uint16_t *lut, int lbits, Pana8Fast *ft) {
    memset(ft, 0, sizeof *ft << PANA8_FAST);
    if (lbits > PANA8_FAST) return;   // (longer codes: the bits do not tell which one it is)
    for (unsigned i = 0; i < 1u << PANA8_FAST; i++) {
        unsigned e = lut[i >> (PANA8_FAST - lbits)], l = e & 0xff, cat = e >> 8;
        if (!l || l + cat > PANA8_FAST) continue;
        unsigned d = cat ? i >> (PANA8_FAST - l - cat) & ((1u << cat) - 1) : 0;
        int diff = cat ? (d >> (cat - 1) ? (int)d : (int)d - (1 << cat) + 1) : 0;
        ft[i] = (Pana8Fast){(int16_t)diff, (uint8_t)(l + cat), 0};
    }
}

// One strip (its n bytes at s) into raw (row length rw). Returns 1 if it has a bit sequence that is no code (its
// samples from there on are left 0), else 0.
static int pana8_decode_strip(const uint8_t *s, size_t n, const uint16_t *lut, int lbits, const Pana8Fast *ft,
                              const unsigned init[4], uint16_t *raw, size_t rw, const PanaStrip *st) {
    unsigned pred[4] = {init[0], init[1], init[2], init[3]};   // top left, bottom left, top right, bottom right
    Pana8Bits b = {s, n, 0, 0, 0};
    int every = lbits > 12;   // a code and its bits: 28 at most (two in a refill), else 32
    for (int y = 0; y < st->h; y += 2) {
        uint16_t *r0 = raw + (size_t)(st->y + y) * rw + st->x, *r1 = r0 + rw;
        for (int x = 0; x < st->w; x += 2) {
            for (int k = 0; k < 4; k++) {
                if (!(k & 1) || every) pana8_refill(&b);   // (unconditionally: refilling when short is a coin toss)
                Pana8Fast f = ft[b.acc >> (64 - PANA8_FAST)];
                int diff = f.diff;
                if (f.bits) {
                    b.acc <<= f.bits;
                    b.left -= f.bits;
                } else {   // a longer one (or no code)
                    unsigned e = lut[b.acc >> (64 - lbits)], l = e & 0xff, cat = e >> 8;
                    if (!l) return 1;
                    // its cat bits after the code; below half of 2^cat: negative (as JPEG's); without branches
                    // (the sign is a coin toss), cat 0 too
                    uint64_t a = b.acc << l;
                    unsigned d = (unsigned)(a >> 1 >> (63 - cat)), half = (1u << cat) >> 1;
                    diff = (int)d - ((int)((1u << cat) - 1) & -(int)(d < half));
                    b.acc = a << cat;
                    b.left -= (int)(l + cat);
                }
                int v = (int)pred[k] + diff;
                pred[k] = v < 0 ? 0 : v > 65535 ? 65535 : (unsigned)v;
            }
            r0[x] = (uint16_t)pred[0];
            r1[x] = (uint16_t)pred[1];
            r0[x + 1] = (uint16_t)pred[2];
            r1[x + 1] = (uint16_t)pred[3];
        }
        pred[0] = r0[0];
        pred[1] = r1[0];
        pred[2] = r0[1];
        pred[3] = r1[1];
    }
    return 0;
}

// The strips in parallel (raw: zeros). Returns 1 if the data is damaged (cut off, a strip with no code),
// 0 if not, -1: out of memory.
static int pana8_decode(const uint8_t *data, size_t len, const ndng_info *in, uint16_t *raw, int nthreads) {
    Tiff t = {data, len, 1};
    uint32_t ifd0 = t32(&t, 4);
    uint16_t *lut = malloc(65536 * sizeof *lut + (sizeof(Pana8Fast) << PANA8_FAST));
    int lbits = 16;
    if (!lut || pana8_table(&t, ifd0, lut, &lbits)) {
        free(lut);
        return -1;
    }
    Pana8Fast *ft = (Pana8Fast *)(lut + 65536);
    pana8_fast(lut, lbits, ft);
    // the predictions before a strip's first block: red, green (the second one at the top right), blue
    unsigned init[4] = {(unsigned)ival(&t, tag(&t, ifd0, 0x3C), 0), (unsigned)ival(&t, tag(&t, ifd0, 0x3D), 0),
                        (unsigned)ival(&t, tag(&t, ifd0, 0x3E), 0), (unsigned)ival(&t, tag(&t, ifd0, 0x3F), 0)};
    int ns = ival(&t, tag(&t, ifd0, 0x42), 0) * ival(&t, tag(&t, ifd0, 0x43), 0);
    _Atomic int damaged = 0;
    _Atomic int *pd = &damaged;
    Tiff *pt = &t;
    const uint16_t *plut = lut;
    const Pana8Fast *pft = ft;
    const unsigned *pinit = init;
    nitro_parallel_n((size_t)ns, nthreads, ^(size_t k) {
        PanaStrip st;
        if (pana8_strip(pt, ifd0, (uint32_t)k, &st)) {   // (checked by rw2_info)
            atomic_store(pd, 1);
            return;
        }
        uint64_t bytes = ((uint64_t)st.bits + 7) / 8, have = st.off < len ? MIN(bytes, (uint64_t)(len - st.off)) : 0;
        if (have < bytes) atomic_store(pd, 1);
        if (pana8_decode_strip(data + (have ? st.off : 0), (size_t)have, plut, lbits, pft, pinit, raw, (size_t)in->raw_w, &st))
            atomic_store(pd, 1);
    });
    free(lut);
    return atomic_load(&damaged);
}

// The raw samples of an RW2 (raw_w x raw_h, raw: zeros) by its format; *pieces: the parts decoded in parallel
// (bands of rows, format 8: its strips). Returns 1 if the data is damaged (what it does not give: 0), else 0;
// -1: out of memory.
static int pana_decode(const uint8_t *data, size_t len, const ndng_info *in, uint16_t *raw, int nthreads, int *pieces) {
    Tiff t = {data, len, 1};
    uint32_t ifd0 = t32(&t, 4);
    *pieces = in->pana_fmt == 8 ? ival(&t, tag(&t, ifd0, 0x42), 0) * ival(&t, tag(&t, ifd0, 0x43), 0) :
              in->pana_fmt == 4 && in->raw_w % 14 ? 1 : (in->raw_h + PANA_BAND - 1) / PANA_BAND;
    return in->pana_fmt == 4 ? pana4_decode(data, len, in, raw, nthreads) :
           in->pana_fmt == 8 ? pana8_decode(data, len, in, raw, nthreads) : pana_packets(data, len, in, raw, nthreads);
}

// Sony's compressed RAW (dcraw's and rawspeed's ARW2): rows of groups of 32 samples, a group the 16 samples of its
// even columns in 16 bytes, then those of its odd ones. 16 bytes from the lowest bit up: the 11-bit largest and
// smallest sample, their places (4 bits each), the other 14 as 7-bit steps above the smallest (scaled by 2, 4, 8
// or 16 when the range needs it). An 11-bit sample doubled is the index of the tone curve, which gives the sample.
static void sony_block(const uint8_t *s, const uint16_t *curve, uint16_t *out) {   // into out[0], out[2] .. out[30]
    uint64_t lo = pana_le64(s), hi = pana_le64(s + 8);
    int max = (int)(lo & 0x7ff), min = (int)(lo >> 11 & 0x7ff), imax = (int)(lo >> 22 & 15), imin = (int)(lo >> 26 & 15);
    int sh = 0;
    while (sh < 4 && 0x80 << sh <= max - min) sh++;
    for (int i = 0, at = 30; i < 16; i++) {
        int v;
        if (i == imax) {
            v = max;
        } else if (i == imin) {
            v = min;
        } else {
            v = ((at <= 121 ? (int)pana_bits128(lo, hi, at, 7) : 0) << sh) + min;   // (imax = imin: a 15th, none)
            v = v > 0x7ff ? 0x7ff : v;
            at += 7;
        }
        out[2 * i] = curve[v << 1];
    }
}

// The raw samples of an ARW (raw: zeros), bands of rows in parallel. Returns 1 if the data is cut off, else 0.
static int sony_decode(const uint8_t *data, size_t len, const ndng_info *in, uint16_t *raw, int nthreads) {
    if (in->sony_fmt) {   // uncompressed: 16-bit samples, or 12-bit ones packed from the lowest bit up (x 4: the levels' scale)
        const uint8_t *d = data + in->raw_off;
        size_t n = len - in->raw_off, row = in->sony_fmt == 1 ? (size_t)in->raw_w * 2 : (size_t)in->raw_w * 3 / 2;
        int w = in->raw_w, h = in->raw_h, fmt = in->sony_fmt;
        nitro_parallel_n((size_t)(h + PANA_BAND - 1) / PANA_BAND, nthreads, ^(size_t b) {
            for (int y = (int)b * PANA_BAND, y1 = MIN(h, y + PANA_BAND); y < y1; y++) {
                const uint8_t *s = d + (size_t)y * row;
                uint16_t *o = raw + (size_t)y * w;
                if ((size_t)(y + 1) * row > n) return;   // (cut off: the rest stays 0)
                if (fmt == 1)
                    for (int x = 0; x < w; x++) o[x] = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8);
                else
                    for (int x = 0; x < w; x += 2, s += 3) {
                        o[x] = (uint16_t)((s[0] | (s[1] & 15) << 8) << 2);
                        o[x + 1] = (uint16_t)((s[1] >> 4 | s[2] << 4) << 2);
                    }
            }
        });
        return (uint64_t)h * row > n;
    }
    // the tone curve (tag 0x7010: four knees of a 14-bit scale): up to the first knee the index itself, then
    // from each knee on steps twice as large as before
    unsigned knee[6] = {0, 0, 0, 0, 0, 4095};
    for (int i = 0; i < 4; i++) knee[i + 1] = in->sony_knee[i] >> 2 & 0xfff;
    uint16_t curve[4096];
    for (int j = 0; j < 4096; j++) curve[j] = (uint16_t)j;
    for (int i = 0; i < 5; i++)
        for (unsigned j = knee[i] + 1; j <= knee[i + 1]; j++) curve[j] = (uint16_t)(curve[j - 1] + (1 << i));
    const uint8_t *d = data + in->raw_off;
    size_t n = len - in->raw_off;
    int w = in->raw_w, h = in->raw_h;
    const uint16_t *pc = curve;
    nitro_parallel_n((size_t)(h + PANA_BAND - 1) / PANA_BAND, nthreads, ^(size_t b) {
        for (int y = (int)b * PANA_BAND, y1 = MIN(h, y + PANA_BAND); y < y1; y++)
            for (int x = 0; x < w; x += 16) {
                size_t at = (size_t)y * w + x;
                if (at + 16 > n) return;   // (cut off: the rest stays 0)
                sony_block(d + at, pc, raw + at - (x & 16) + (x >> 4 & 1));
            }
    });
    return (uint64_t)w * h > n;
}

static const float xyz_rgb[9] = {0.412453f, 0.357580f, 0.180423f, 0.212671f, 0.715160f,
                                 0.072169f, 0.019334f, 0.119193f, 0.950227f};   // linear sRGB -> XYZ (D65)

int ndng_decode(const uint8_t *data, size_t len, const ndng_info *in, uint8_t *bgrx, size_t pitch, int nthreads,
                int *nbands) {
    Tiff t = {data, len, !in->big_endian};
    int rw = in->raw_w, rh = in->raw_h;
    if (in->kind == NDNG_ARW && in->raw_off >= len) return -1;   // (no raw data: the caller shows the JPEG)
    uint16_t *raw = in->kind != NDNG_DNG ? calloc((size_t)rw * rh, 2) : malloc((size_t)rw * rh * 2);
    if (!raw) return -1;
    // 1. the raw samples
    int damaged = 0, pieces = 1;
    if (in->kind == NDNG_RW2 && (damaged = pana_decode(data, len, in, raw, nthreads, &pieces)) < 0) {
        free(raw);
        return -1;
    }
    if (in->kind == NDNG_ARW) {
        damaged = sony_decode(data, len, in, raw, nthreads);
        pieces = (rh + PANA_BAND - 1) / PANA_BAND;
    }
    _Atomic int failed = 0, parts = 0;   // (parts: the DNG's tiles, or the pieces its few long scans were cut into)
    _Atomic int *pf = &failed, *pparts = &parts;
    int across = in->tile_w ? (rw + in->tile_w - 1) / in->tile_w : 1;   // (an RW2 / ARW: no tiles)
    const ndng_info *pin = in;
    Tiff *pt = &t;
    uint16_t *praw = raw;
    // few long lossless JPEG scans (one strip ...): one after the other, each decoded in parallel
    int par = in->compression == 7 && in->ntiles < 4 && nthreads != 1;
    if (in->kind == NDNG_DNG) nitro_parallel_n((size_t)in->ntiles, par ? 1 : nthreads, ^(size_t i) {
        Entry eo = {pin->tile_off_type, (uint32_t)pin->ntiles, pin->tile_off_pos, 1};
        Entry ec = {pin->tile_cnt_type, (uint32_t)pin->ntiles, pin->tile_cnt_pos, 1};
        uint64_t off = (uint64_t)tiff_val(pt, eo, (uint32_t)i), cnt = (uint64_t)tiff_val(pt, ec, (uint32_t)i);
        if (off >= len || cnt > len - off) {
            atomic_store(pf, 1);
            return;
        }
        int tx = (int)(i % (size_t)across) * pin->tile_w, ty = (int)(i / (size_t)across) * pin->tile_h;
        int w = MIN(pin->tile_w, rw - tx), h = MIN(pin->tile_h, rh - ty);
        const uint8_t *src = data + off;
        size_t k = 1;   // (the pieces a long scan was decoded in)
        if (pin->compression == 7 && pin->tile_w == rw && ty + pin->tile_h <= rh) {   // whole rows: in place
            if (ljpeg_decode(src, (size_t)cnt, praw + (size_t)ty * rw, rw, pin->tile_h, (size_t)rw, par, &k)) atomic_store(pf, 1);
        } else if (pin->compression == 7) {
            // a whole tile is coded (also its part beyond the image): decode into a scratch buffer
            uint16_t *tile = malloc((size_t)pin->tile_w * pin->tile_h * 2);
            if (!tile || ljpeg_decode(src, (size_t)cnt, tile, pin->tile_w, pin->tile_h, (size_t)pin->tile_w, par, &k)) {
                free(tile);
                atomic_store(pf, 1);
                return;
            }
            for (int y = 0; y < h; y++) memcpy(praw + (size_t)(ty + y) * rw + tx, tile + (size_t)y * pin->tile_w, (size_t)w * 2);
            free(tile);
        } else {
            int bytes = pin->bps / 8;
            if ((uint64_t)pin->tile_w * h * bytes > cnt) {
                atomic_store(pf, 1);
                return;
            }
            for (int y = 0; y < h; y++) {
                const uint8_t *s = src + (size_t)y * pin->tile_w * bytes;
                uint16_t *o = praw + (size_t)(ty + y) * rw + tx;
                if (bytes == 1)
                    for (int x = 0; x < w; x++) o[x] = s[x];
                else if (pt->le)
                    for (int x = 0; x < w; x++) o[x] = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8);
                else
                    for (int x = 0; x < w; x++) o[x] = (uint16_t)(s[2 * x] << 8 | s[2 * x + 1]);
            }
        }
        atomic_fetch_add(pparts, (int)MIN(k, (size_t)1 << 20));
    });
    if (atomic_load(&failed)) {
        free(raw);
        return -1;
    }
    if (nbands) *nbands = in->kind != NDNG_DNG ? pieces : MAX(1, atomic_load(&parts));
    // 2. colour: camera -> linear sRGB (rows normalised so white stays white), white balance
    double cam_rgb[9], rgb_cam[9];
    for (int i = 0; i < 3; i++) {
        double sum = 0;
        for (int j = 0; j < 3; j++) {
            double v = 0;
            for (int k = 0; k < 3; k++) v += in->cam_xyz[i * 3 + k] * xyz_rgb[k * 3 + j];
            cam_rgb[i * 3 + j] = v;
            sum += v;
        }
        for (int j = 0; j < 3; j++) cam_rgb[i * 3 + j] /= sum ? sum : 1;
    }
    if (invert3(cam_rgb, rgb_cam)) {
        free(raw);
        return -1;
    }
    double wb[3], wbmin = 1e9;
    for (int c = 0; c < 3; c++) {
        wb[c] = 1.0 / in->neutral[c];
        wbmin = MIN(wbmin, wb[c]);
    }
    float scale[4], black[4];   // per 2x2 position: (v - black) * scale, white balance included
    for (int i = 0; i < 4; i++) {
        black[i] = in->black[i];
        float range = in->white - in->black[i];
        scale[i] = range > 0 ? (float)(wb[in->cfa[i]] / wbmin / range) : 0;
    }
    float exposure = powf(2.0f, MIN(MAX(in->exposure + in->ev, -8.0f), 8.0f));
    float m[9];
    for (int i = 0; i < 9; i++) m[i] = (float)rgb_cam[i] * exposure;
    // linear 0..2 -> sRGB 8-bit, through a simple tone curve: raw converters brighten the mid
    // tones (+0.6 EV here) and roll the highlights off softly instead of clipping them
    uint8_t lut[8193];
    for (int i = 0; i <= 8192; i++) {
        double x = i / 4096.0 * 1.5;
        double v = x <= 0.75 ? x : 0.75 + 0.25 * (1 - exp(-(x - 0.75) / 0.25));
        v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
        lut[i] = (uint8_t)lrint(MIN(MAX(v, 0), 1) * 255);
    }
    // 3. demosaic and convert, in bands of rows
    int ax = in->area[1], ay = in->area[0], aw = in->area[3] - ax, ah = in->area[2] - ay;
    int cx = in->crop[0], cy = in->crop[1], ow = in->crop[2], oh = in->crop[3];
    // per column / row black level deltas of the active area; the linearization table
    float *bh = calloc((size_t)aw + (size_t)ah + 32768, sizeof(float)), *bv = bh ? bh + aw : NULL;
    if (!bh) {
        free(raw);
        return -1;
    }
    const uint16_t *lin = NULL;
    int lin_n = 0;
    if (in->lin) {
        uint16_t *lintab = (uint16_t *)(bv + ah);
        lin_n = MIN(in->lin_n, 65536);
        for (int i = 0; i < lin_n; i++) lintab[i] = (uint16_t)tiff_val(&t, (Entry){3, (uint32_t)in->lin_n, (uint32_t)(in->lin - data), 1}, (uint32_t)i);
        lin = lintab;
    }
    if (in->delta_h[1]) {
        Entry e = {in->delta_h[0], in->delta_h[1], in->delta_h[2], 1};
        for (int i = 0; i < aw && (uint32_t)i < e.count; i++) bh[i] = (float)tiff_val(&t, e, (uint32_t)i);
    }
    if (in->delta_v[1]) {
        Entry e = {in->delta_v[0], in->delta_v[1], in->delta_v[2], 1};
        for (int i = 0; i < ah && (uint32_t)i < e.count; i++) bv[i] = (float)tiff_val(&t, e, (uint32_t)i);
    }
    Dev dev = {raw, (size_t)rw, ax, ay, aw, ah, lin, lin_n, bh, bv, {0}, {0}};
    memcpy(dev.black, black, sizeof black);
    memcpy(dev.scale, scale, sizeof scale);
    const Dev *pdev = &dev;
    const float *pm = m;
    const uint8_t *plut = lut;
    const int *pcfa = in->cfa;
    if (in->half) {   // half the size: each 2 x 2 block of samples a pixel (red, the greens' mean, blue)
        int hw = ow / 2, hh = oh / 2, ce[2], co[2];   // the block's colours: its rows' even / odd column
        for (int r = 0; r < 2; r++) {
            ce[r] = pcfa[((cy + r) & 1) * 2 + (cx & 1)];
            co[r] = pcfa[((cy + r) & 1) * 2 + ((cx + 1) & 1)];
        }
        const int *pce = ce, *pco = co;
        nitro_parallel_n(((size_t)hh + 31) / 32, nthreads, ^(size_t band) {
            float *mem = malloc(sizeof(float) * (size_t)MAX(hw, 1) * 4);
            if (!mem) return;
            float *e[2] = {mem, mem + hw}, *o[2] = {mem + 2 * (size_t)hw, mem + 3 * (size_t)hw};
            for (int y = (int)band * 32, y1 = MIN(hh, y + 32); y < y1; y++) {
                for (int r = 0; r < 2; r++) norm_row(pdev, cy + 2 * y + r, cx, hw, e[r], o[r]);
                uint32_t *out = (uint32_t *)(bgrx + (size_t)y * pitch);   // B G R X
                for (int x = 0; x < hw; x++) {
                    float c[3] = {0, 0, 0};
                    for (int r = 0; r < 2; r++) {
                        c[pce[r]] += e[r][x] * (pce[r] == 1 ? 0.5f : 1);
                        c[pco[r]] += o[r][x] * (pco[r] == 1 ? 0.5f : 1);
                    }
                    float R = pm[0] * c[0] + pm[1] * c[1] + pm[2] * c[2], G = pm[3] * c[0] + pm[4] * c[1] + pm[5] * c[2],
                          B = pm[6] * c[0] + pm[7] * c[1] + pm[8] * c[2];
                    #define HQ(X) (!((X) > 0) ? 0 : (X) >= 2 ? 8192 : (int)((X) * 4096))   // (as develop_row's Q)
                    out[x] = plut[HQ(B)] | plut[HQ(G)] << 8 | plut[HQ(R)] << 16 | 0xFF000000u;
                    #undef HQ
                }
            }
            free(mem);
        });
        free(bh);
        free(raw);
        return damaged;
    }
    int npairs = (ow + 1) / 2, n = npairs + 2;   // n: samples per row and plane (window: +-2 columns)
    size_t bands = (size_t)(oh + 31) / 32;
    nitro_parallel_n(bands, nthreads, ^(size_t band) {
        int y0 = (int)band * 32, y1 = MIN(y0 + 32, oh);
        float *mem = malloc(sizeof(float) * (size_t)n * 10 + sizeof(uint16_t) * (size_t)npairs * 6);
        if (!mem) return;
        float *ring[5][2];   // window rows (by row index mod 5): even / odd columns
        for (int k = 0; k < 5; k++) {
            ring[k][0] = mem + (size_t)n * (2 * k);
            ring[k][1] = mem + (size_t)n * (2 * k + 1);
        }
        uint16_t *ie = (uint16_t *)(mem + (size_t)n * 10), *io = ie + 3 * npairs;
        for (int r = 0; r < 4; r++) norm_row(pdev, cy + y0 + r - 2, cx - 2, n, ring[r % 5][0], ring[r % 5][1]);
        for (int y = y0; y < y1; y++) {
            int r = y - y0 + 4;   // the window's newest row
            norm_row(pdev, cy + y + 2, cx - 2, n, ring[r % 5][0], ring[r % 5][1]);
            float *e[5], *o[5];
            for (int k = 0; k < 5; k++) {
                e[k] = ring[(r - 4 + k) % 5][0];
                o[k] = ring[(r - 4 + k) % 5][1];
            }
            int sy = cy + y, ce = pcfa[(sy & 1) * 2 + (cx & 1)], co = pcfa[(sy & 1) * 2 + ((cx + 1) & 1)];
            develop_row(e, o, npairs, ce == 1, ce == 0 || co == 0, pm, ie, io);
            uint32_t *out = (uint32_t *)(bgrx + (size_t)y * pitch);   // B G R X
            #define PACK(I, k) (plut[I[k]] | plut[I[npairs + (k)]] << 8 | plut[I[2 * npairs + (k)]] << 16 | 0xFF000000u)
            for (int k = 0; k < ow / 2; k++) {
                out[2 * k] = PACK(ie, k);
                out[2 * k + 1] = PACK(io, k);
            }
            if (ow & 1) out[ow - 1] = PACK(ie, ow / 2);
            #undef PACK
        }
        free(mem);
    });
    free(bh);
    free(raw);
    return damaged;
}
