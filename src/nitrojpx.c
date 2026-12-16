// SPDX-License-Identifier: MIT AND BSD-2-Clause
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// Written from ITU-T T.800 (06/2019), without another decoder's code: codestream syntax
// (annex A), geometry, packet headers and tag trees (B), MQ (C), coefficient coding (D),
// inverse quantization (E), inverse wavelets (F), component transforms (G), ROI (H), JP2 (I).
// HTJ2K (ITU-T T.814): its code-blocks' decoder (ht_decode and its readers and tables) is ported
// from OpenJPH (https://github.com/aous72/OpenJPH, BSD-2-Clause), under its license:
//
// Copyright (c) 2019, Aous Naman
// Copyright (c) 2019, Kakadu Software Pty Ltd, Australia
// Copyright (c) 2019, The University of New South Wales, Sydney, Australia
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice, this
//    list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
// DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
// FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
// OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
#include "nitrojpx.h"
#include "nitro_bytes.h"   // be16, be32
#include "nitro_pixel.h"   // imin, imax, cdiv, nitro_mul255, nitro_clamp8
#include "nitro_os.h"
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LEVELS 33
#define BANDS (3 * (LEVELS - 1) + 1)
// (an image a document embeds; NJPX_IMAGE: a picture file, four and sixteen times these)
#define MEM_LIMIT ((size_t)512 << 20)
#define SAMPLE_LIMIT ((size_t)64 << 20)
#define ITEM_LIMIT 1000000
#define POC_LIMIT 32

static int cshift(int a, int n) { return (int)(((int64_t)a + ((int64_t)1 << n) - 1) >> n); }
// Where band g of groups starts when n rows (or strips) are cut into that many: band g is [part(g), part(g + 1)).
static inline int part(int n, size_t g, int groups) { return (int)((int64_t)n * (int64_t)g / groups); }
static int ilog(unsigned a) { int n = 0; while (a >>= 1) n++; return n; }

typedef struct {
    int nl, cbx, cby, style, reversible, pp[LEVELS];
    int quant, guard, nq, exp[BANDS], mant[BANDS], roi;
    int have_cod, have_qcd;
    int coc, qcc;   // set by this header's COC / QCC: they win over its COD / QCD in either order (A.6)
} Coding;
typedef struct {
    const uint8_t *p, *end;
    unsigned byte;
    int left, error;
} Bits;

// Packet headers and raw coding segments both stuff one bit after an FF byte (B.10.1, D.6).
static unsigned bits(Bits *b, int n) {
    unsigned v = 0;
    if (n < 0 || n > 31) { b->error = 1; return 0; }
    while (n--) {
        if (!b->left) {
            int count = b->byte == 255 ? 7 : 8;
            if (b->p == b->end) { b->error = 1; return 0; }
            b->byte = *b->p++;
            if (count == 7 && (b->byte & 128)) b->error = 1;
            b->left = count;
        }
        v = (v << 1) | ((b->byte >> --b->left) & 1);
    }
    return v;
}

typedef struct { uint16_t qe; uint8_t nmps, nlps, sw; } Qe;
static const Qe qe[47] = {
    {0x5601,1,1,1},{0x3401,2,6,0},{0x1801,3,9,0},{0x0ac1,4,12,0},{0x0521,5,29,0},
    {0x0221,38,33,0},{0x5601,7,6,1},{0x5401,8,14,0},{0x4801,9,14,0},{0x3801,10,14,0},
    {0x3001,11,17,0},{0x2401,12,18,0},{0x1c01,13,20,0},{0x1601,29,21,0},{0x5601,15,14,1},
    {0x5401,16,14,0},{0x5101,17,15,0},{0x4801,18,16,0},{0x3801,19,17,0},{0x3401,20,18,0},
    {0x3001,21,19,0},{0x2801,22,19,0},{0x2401,23,20,0},{0x2201,24,21,0},{0x1c01,25,22,0},
    {0x1801,26,23,0},{0x1601,27,24,0},{0x1401,28,25,0},{0x1201,29,26,0},{0x1101,30,27,0},
    {0x0ac1,31,28,0},{0x09c1,32,29,0},{0x08a1,33,30,0},{0x0521,34,31,0},{0x0441,35,32,0},
    {0x02a1,36,33,0},{0x0221,37,34,0},{0x0141,38,35,0},{0x0111,39,36,0},{0x0085,40,37,0},
    {0x0049,41,38,0},{0x0025,42,39,0},{0x0015,43,40,0},{0x0009,44,41,0},{0x0005,45,42,0},
    {0x0001,45,43,0},{0x5601,46,46,0}
};
typedef struct { const uint8_t *p; size_t n, at; uint32_t a, c; int ct; } Mq;
static unsigned mqbyte(const Mq *m, size_t at) { return at < m->n ? m->p[at] : 255; }
static void mq_bytein(Mq *m) {
    unsigned next = mqbyte(m, m->at + 1);
    if (mqbyte(m, m->at) == 255) {
        if (next > 0x8f) { m->c += 0xff00; m->ct = 8; }
        else { if (m->at < m->n) m->at++; m->c += next << 9; m->ct = 7; }
    } else { if (m->at < m->n) m->at++; m->c += next << 8; m->ct = 8; }
}
static void mq_init(Mq *m, const uint8_t *p, size_t n) {
    memset(m, 0, sizeof(*m)); m->p = p; m->n = n;
    m->c = mqbyte(m, 0) << 16; mq_bytein(m); m->c <<= 7; m->ct -= 7; m->a = 0x8000;
}
static int mq_bit(Mq *m, uint8_t *cx) {
    unsigned i = *cx >> 1, mps = *cx & 1, q = qe[i].qe;
    int d;
    m->a -= q;
    if ((m->c >> 16) < q) {
        if (m->a < q) { d = (int)mps; *cx = (uint8_t)(qe[i].nmps << 1 | mps); }
        else { d = 1 - (int)mps; *cx = (uint8_t)(qe[i].nlps << 1 | (mps ^ qe[i].sw)); }
        m->a = q;
    } else {
        m->c -= q << 16;
        if (m->a & 0x8000) return (int)mps;
        if (m->a < q) { d = 1 - (int)mps; *cx = (uint8_t)(qe[i].nlps << 1 | (mps ^ qe[i].sw)); }
        else { d = (int)mps; *cx = (uint8_t)(qe[i].nmps << 1 | mps); }
    }
    do { if (!m->ct) mq_bytein(m); m->a <<= 1; m->c <<= 1; m->ct--; } while (!(m->a & 0x8000));
    return d;
}
static void contexts(uint8_t cx[19]) { memset(cx, 0, 19); cx[0] = 4 << 1; cx[17] = 3 << 1; cx[18] = 46 << 1; }

typedef struct { int low, value; } Node;
typedef struct { int levels, w[16], h[16], off[16]; Node *node; } Tree;
typedef struct Segment { struct Segment *next; uint8_t *data; size_t len; int first, passes, capacity; } Segment;
typedef struct {
    int x0, y0, x1, y1, passes, zbp, lblock;
    Segment *first, *last;
} Block;
typedef struct { int orient, x0, y0, x1, y1, nx, ny, mb; double step; Block *cb; Tree inc, zero; } Band;
typedef struct { Band band[3]; } Precinct;
typedef struct { int x0, y0, x1, y1, px0, py0, nx, ny; Precinct *prec; } Resolution;
typedef struct { int x0, y0, x1, y1, stride; Resolution res[LEVELS]; void *plane; } Component;   // (plane: int32 if reversible, else float)
typedef struct { int r0, c0, l1, r1, c1, order; } Progression;
typedef struct { uint64_t key[5]; unsigned progression; int c, r, p, l; } Packet;
typedef struct {
    int started, parts, done, x0, y0, x1, y1, layers, order, mct, flags, own_poc;
    int broken;   // (a damaged packet or tile-part: its later tile-parts skipped, what was read decoded)
    int poc_cap, poc_part;   // (poc: its list, growing over the tile-parts; poc_part: this tile-part header's)
    Coding coding[NJPX_MAX_COMPS]; Component comp[NJPX_MAX_COMPS];
    Progression *poc; int npoc;
    Packet *packets; size_t npackets, available, next;
} Tile;
typedef struct {
    size_t memory, items, mem_limit, sample_limit, item_limit;
    int xs, ys, x0, y0, tw, th, tx0, ty0, nx, ny, nc, siz, layers, order, mct, flags;
    int prec[NJPX_MAX_COMPS], sign[NJPX_MAX_COMPS], dx[NJPX_MAX_COMPS], dy[NJPX_MAX_COMPS];
    Coding coding[NJPX_MAX_COMPS]; Tile *tiles;
    int colorspace, alpha, premult, raw_colors, serial;
    int reduce, ox0, oy0, oxs, oys;   // (NJPX_REDUCE: the levels left out; the output grid, reduced)
    Progression poc[POC_LIMIT]; int npoc;
    const uint8_t *palette, *cmap, *cdef, *icc; size_t plen, mlen, dlen, icc_len;
    uint16_t *output;
    int damaged;   // (truncated or damaged: what could be read is decoded, the rest left mid grey)
} Jpx;

// Account for every allocation, including compressed code-block data and packet/tag-tree state.
// Coefficient workers share this budget; reserve before allocating, including on failure.
static int reserve(Jpx *j, size_t n) {
    size_t used = __atomic_load_n(&j->memory, __ATOMIC_RELAXED);
    do {
        if (used > j->mem_limit || n > j->mem_limit - used) return -1;
    } while (!__atomic_compare_exchange_n(&j->memory, &used, used + n, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return 0;
}
static void *jalloc(Jpx *j, size_t n) {
    if (n > SIZE_MAX - sizeof(size_t) || reserve(j, n)) return NULL;
    size_t *p = calloc(1, n + sizeof(size_t));
    if (!p) { __atomic_fetch_sub(&j->memory, n, __ATOMIC_RELAXED); return NULL; }
    *p = n; return p + 1;
}
static void jfree(Jpx *j, void *v) {
    if (v) { size_t *p = (size_t *)v - 1; __atomic_fetch_sub(&j->memory, *p, __ATOMIC_RELAXED); free(p); }
}
static int append(Jpx *j, Segment *s, const uint8_t *p, size_t n) {
    if (reserve(j, n)) return -1;
    size_t *q = s->data ? (size_t *)s->data - 1 : NULL;
    q = realloc(q, sizeof(size_t) + s->len + n);
    if (!q) { __atomic_fetch_sub(&j->memory, n, __ATOMIC_RELAXED); return -1; }
    q[0] = s->len + n; s->data = (uint8_t *)(q + 1);
    memcpy(s->data + s->len, p, n); s->len += n; return 0;
}
static int tree_new(Jpx *j, Tree *t, int w, int h) {
    int total = 0;
    while (1) {
        int l = t->levels++;
        if (l >= 16 || (int64_t)w * h > ITEM_LIMIT - total) return -1;
        t->w[l] = w; t->h[l] = h; t->off[l] = total; total += w * h;
        if (w == 1 && h == 1) break;
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
    t->node = jalloc(j, (size_t)total * sizeof(Node));
    if (!t->node) return -1;
    for (int i = 0; i < total; i++) t->node[i].value = INT_MAX;
    return 0;
}
static int tree_read(Tree *t, int x, int y, int threshold, Bits *b) {
    int low = 0, value = INT_MAX;
    for (int l = t->levels - 1; l >= 0; l--) {
        Node *n = &t->node[t->off[l] + (y >> l) * t->w[l] + (x >> l)];
        if (low > n->low) n->low = low;
        while (n->low < threshold && n->low < n->value && !b->error) {
            if (bits(b, 1)) n->value = n->low;
            else n->low++;
        }
        low = n->low; value = n->value;
    }
    return value;
}

// --- marker segments (annex A) ---------------------------------------------------------------
static int coding(Coding *c, const uint8_t *p, size_t n, int explicit_precincts) {
    if (n < 5 || p[0] >= LEVELS || p[1] > 8 || p[2] > 8 || p[1] + p[2] > 8 || (p[3] & 128) || p[4] > 1) return -1;   // (64: HT, T.814)
    c->nl = p[0]; c->cbx = p[1] + 2; c->cby = p[2] + 2; c->style = p[3]; c->reversible = p[4];
    if (n != (size_t)(5 + (explicit_precincts ? c->nl + 1 : 0))) return -1;
    for (int r = 0; r <= c->nl; r++) {
        c->pp[r] = explicit_precincts ? p[5 + r] : 255;
        if (r && (!(c->pp[r] & 15) || !(c->pp[r] >> 4))) return -1;
    }
    c->have_cod = 1; return 0;
}
static int quant(Coding *c, const uint8_t *p, size_t n) {
    if (n < 2 || (p[0] & 31) > 2) return -1;
    c->quant = p[0] & 31; c->guard = p[0] >> 5;
    if (c->quant && ((n - 1) & 1)) return -1;
    c->nq = (int)(n - 1) / (c->quant ? 2 : 1);
    if (c->nq < 1 || c->nq > BANDS || (c->quant == 1 && c->nq != 1)) return -1;
    for (int i = 0; i < c->nq; i++) {
        unsigned v = c->quant ? be16(p + 1 + 2 * i) : (unsigned)p[1 + i] << 8;
        c->exp[i] = v >> 11; c->mant[i] = v & 2047;
    }
    c->have_qcd = 1; return 0;
}
static int marker(Jpx *j, Tile *t, unsigned m, const uint8_t *p, size_t n) {
    Coding *c = t ? t->coding : j->coding;
    if (m == 0xff51) {
        if (t || j->siz || n < 36) return -1;
        // Part 2 capabilities cannot be interpreted as Part 1 coding styles; Part 15 (HTJ2K) is decoded.
        if (be16(p) & 0x8000) return -1;
        uint32_t v[8];
        for (int i = 0; i < 8; i++) { v[i] = be32(p + 2 + 4 * i); if (v[i] > (1u << 28)) return -1; }
        j->xs = (int)v[0]; j->ys = (int)v[1]; j->x0 = (int)v[2]; j->y0 = (int)v[3];
        j->tw = (int)v[4]; j->th = (int)v[5]; j->tx0 = (int)v[6]; j->ty0 = (int)v[7]; j->nc = (int)be16(p + 34);
        if (j->nc < 1 || j->nc > NJPX_MAX_COMPS || n != 36u + 3u * j->nc ||
            j->xs <= j->x0 || j->ys <= j->y0 || !j->tw || !j->th || j->tx0 > j->x0 || j->ty0 > j->y0 ||
            j->tx0 + j->tw <= j->x0 || j->ty0 + j->th <= j->y0 ||
            (uint64_t)(cshift(j->xs, j->reduce) - cshift(j->x0, j->reduce)) * (cshift(j->ys, j->reduce) - cshift(j->y0, j->reduce)) * j->nc >
                j->sample_limit) return -1;   // (of the output's grid: a huge image can be asked for reduced)
        j->nx = cdiv(j->xs - j->tx0, j->tw); j->ny = cdiv(j->ys - j->ty0, j->th);
        if ((int64_t)j->nx * j->ny > 65535) return -1;
        for (int i = 0; i < j->nc; i++) {
            j->prec[i] = (p[36 + 3 * i] & 127) + 1; j->sign[i] = p[36 + 3 * i] >> 7;
            j->dx[i] = p[37 + 3 * i]; j->dy[i] = p[38 + 3 * i];
            if (j->prec[i] > 16 || !j->dx[i] || !j->dy[i]) return -1;
            if (cdiv(j->xs, j->dx[i]) <= cdiv(j->x0, j->dx[i]) ||
                cdiv(j->ys, j->dy[i]) <= cdiv(j->y0, j->dy[i])) return -1;
        }
        j->siz = 1;
    } else if (m == 0xff52) {
        if (!j->siz || n < 10 || p[0] > 7 || p[1] > 4 || !be16(p + 2) || p[4] > 1) return -1;
        if (t) { t->flags = p[0]; t->order = p[1]; t->layers = (int)be16(p + 2); t->mct = p[4]; }
        else { j->flags = p[0]; j->order = p[1]; j->layers = (int)be16(p + 2); j->mct = p[4]; }
        Coding check = {0};   // (checked also when every component's COC wins over it)
        if (coding(&check, p + 5, n - 5, p[0] & 1)) return -1;
        for (int i = 0; i < j->nc; i++) if (!c[i].coc && coding(c + i, p + 5, n - 5, p[0] & 1)) return -1;
    } else if (m == 0xff53) {
        if (!j->siz || n < 7 || p[0] >= j->nc || p[1] > 1) return -1;
        c[p[0]].coc = 1;
        return coding(c + p[0], p + 2, n - 2, p[1] & 1);
    } else if (m == 0xff5c) {
        if (!j->siz) return -1;
        Coding check = {0};
        if (quant(&check, p, n)) return -1;
        for (int i = 0; i < j->nc; i++) if (!c[i].qcc && quant(c + i, p, n)) return -1;
    } else if (m == 0xff5d) {
        if (!j->siz || n < 3 || p[0] >= j->nc) return -1;
        c[p[0]].qcc = 1;
        return quant(c + p[0], p + 1, n - 1);
    } else if (m == 0xff5e) {
        if (!j->siz || n != 3 || p[0] >= j->nc || p[1] || p[2] > 30) return -1;
        c[p[0]].roi = p[2];
    } else if (m == 0xff5f) {
        if (!j->siz || !n || n % 7) return -1;   // component indices: nc <= 16
        // 32 volumes a header: the main header's in j, a tile's added over its tile-parts (A.6.6)
        if (n / 7 > (size_t)(POC_LIMIT - (t ? t->poc_part : j->npoc))) return -1;
        if (t && t->npoc + (int)(n / 7) > t->poc_cap) {
            int cap = t->npoc + (int)(n / 7) + POC_LIMIT;
            if (cap > POC_LIMIT * 256) return -1;   // (at most 255 tile-parts)
            Progression *q = jalloc(j, (size_t)cap * sizeof(Progression));
            if (!q) return -1;
            if (t->npoc) memcpy(q, t->poc, (size_t)t->npoc * sizeof(Progression));
            jfree(j, t->poc); t->poc = q; t->poc_cap = cap;
        }
        if (t) t->poc_part += (int)(n / 7);
        Progression *poc = t ? t->poc : j->poc;
        int *count = t ? &t->npoc : &j->npoc;
        for (size_t i = 0; i < n; i += 7) {
            Progression q = {p[i], p[i + 1], (int)be16(p + i + 2), p[i + 4], p[i + 5], p[i + 6]};
            if (q.r0 >= q.r1 || q.r1 > 33 || q.c0 >= q.c1 || q.c1 > j->nc || !q.l1 || q.order > 4) return -1;
            poc[(*count)++] = q;
        }
    } else if (m == 0xff50) {   // CAP: only Part 15's capabilities (HT code-blocks)
        if (!j->siz || n < 4 || (be32(p) & ~(1u << (32 - 15)))) return -1;
    } else if (m != 0xff64 && m != 0xff55 && m != 0xff57 && m != 0xff58 && m != 0xff59 && m != 0xff63) {
        // COM, TLM, PLM, PLT, CPF (a profile) and CRG (where the components' samples lie) have no
        // effect on the decoded samples; do not silently ignore coding extensions or packet headers
        // stored elsewhere.
        return -1;
    }
    return 0;
}

// --- tile geometry, precincts, code-blocks, progression (annex B) -------------------------------
static int band_new(Jpx *j, Band *b, const Coding *c, const Component *tc, int r, int orient, int px, int py, int precision) {
    int n = c->nl - r + (r != 0), bx = orient & 1, by = orient >> 1;
    b->orient = orient;
    int x0 = cshift(tc->x0 - (bx ? (1 << (n - 1)) : 0), n);
    int y0 = cshift(tc->y0 - (by ? (1 << (n - 1)) : 0), n);
    int x1 = cshift(tc->x1 - (bx ? (1 << (n - 1)) : 0), n);
    int y1 = cshift(tc->y1 - (by ? (1 << (n - 1)) : 0), n);
    int ppx = (c->pp[r] & 15) - (r != 0), ppy = (c->pp[r] >> 4) - (r != 0);
    b->x0 = imax(x0, px << ppx); b->x1 = imin(x1, (px + 1) << ppx);
    b->y0 = imax(y0, py << ppy); b->y1 = imin(y1, (py + 1) << ppy);
    if (b->x1 <= b->x0 || b->y1 <= b->y0) return 0;
    int cbx = imin(c->cbx, ppx), cby = imin(c->cby, ppy);
    int cx0 = b->x0 >> cbx, cy0 = b->y0 >> cby;
    b->nx = cshift(b->x1, cbx) - cx0; b->ny = cshift(b->y1, cby) - cy0;
    if ((size_t)b->nx * b->ny > j->item_limit - j->items) return -1;
    j->items += (size_t)b->nx * b->ny;
    int q = r ? 3 * (r - 1) + orient : 0;
    int exponent = c->exp[c->quant == 1 ? 0 : q];
    if (c->quant == 1 && q) exponent -= (q - 1) / 3;
    if (c->quant != 1 && q >= c->nq) return -1;
    b->mb = c->guard + exponent - 1 + c->roi;
    if (b->mb < 0 || b->mb > 30) return -1;
    b->step = c->reversible ? 1 : ldexp(1 + c->mant[c->quant == 1 ? 0 : q] / 2048.0,
                                                         precision + bx + by - exponent);
    b->cb = jalloc(j, (size_t)b->nx * b->ny * sizeof(Block));
    if (!b->cb || tree_new(j, &b->inc, b->nx, b->ny) || tree_new(j, &b->zero, b->nx, b->ny)) return -1;
    for (int y = 0; y < b->ny; y++) for (int x = 0; x < b->nx; x++) {
        Block *cb = b->cb + y * b->nx + x;
        cb->x0 = imax(b->x0, (cx0 + x) << cbx); cb->x1 = imin(b->x1, (cx0 + x + 1) << cbx);
        cb->y0 = imax(b->y0, (cy0 + y) << cby); cb->y1 = imin(b->y1, (cy0 + y + 1) << cby);
        cb->lblock = 3;
    }
    return 0;
}
static int packet_cmp(const void *aa, const void *bb) {
    const Packet *a = aa, *b = bb;
    if (a->progression != b->progression) return a->progression < b->progression ? -1 : 1;
    for (int i = 0; i < 5; i++) if (a->key[i] != b->key[i]) return a->key[i] < b->key[i] ? -1 : 1;
    return 0;
}
static void packet_order(const Jpx *j, Tile *t) {
    for (size_t i = t->next; i < t->npackets; i++) {
        Packet *p = t->packets + i;
        int order = t->order;
        p->progression = t->npoc ? UINT_MAX : 0;
        for (int k = 0; k < t->npoc; k++) {
            const Progression *q = t->poc + k;
            if (p->r >= q->r0 && p->r < q->r1 && p->c >= q->c0 && p->c < q->c1 && p->l < q->l1) {
                p->progression = (unsigned)k; order = q->order; break;
            }
        }
        Resolution *rs = &t->comp[p->c].res[p->r];
        int pp = t->coding[p->c].pp[p->r], n = t->coding[p->c].nl - p->r;
        int x = p->p % rs->nx, y = p->p / rs->nx;
        uint64_t xx = (uint64_t)(x + rs->px0) * ((uint64_t)1 << ((pp & 15) + n)) * j->dx[p->c];
        uint64_t yy = (uint64_t)(y + rs->py0) * ((uint64_t)1 << ((pp >> 4) + n)) * j->dy[p->c];
        if (!x && xx < (unsigned)t->x0) xx = (unsigned)t->x0;
        if (!y && yy < (unsigned)t->y0) yy = (unsigned)t->y0;
        uint64_t l = (unsigned)p->l, r = (unsigned)p->r, c = (unsigned)p->c, pos = (unsigned)p->p;
        uint64_t keys[5][5] = {{l,r,c,pos,0},{r,l,c,pos,0},{r,yy,xx,c,l},{yy,xx,c,r,l},{c,yy,xx,r,l}};
        memcpy(p->key, keys[order], sizeof(p->key));
    }
    // The consumed prefix is the inclusion map: overlapping volumes never repeat a
    // packet, including when a later tile-part supplies a new POC (B.12.2).
    qsort(t->packets + t->next, t->npackets - t->next, sizeof(Packet), packet_cmp);
    t->available = t->next;
    while (t->available < t->npackets && t->packets[t->available].progression != UINT_MAX) t->available++;
}
static int tile_new(Jpx *j, Tile *t) {
    size_t count = 0;
    if (!t->layers || (t->mct && j->nc < 3)) return -1;
    for (int c = 0; c < j->nc; c++) {
        Component *tc = t->comp + c; Coding *co = t->coding + c;
        if (!co->have_cod || !co->have_qcd || co->nl > 28) return -1;
        tc->x0 = cdiv(t->x0, j->dx[c]); tc->x1 = cdiv(t->x1, j->dx[c]);
        tc->y0 = cdiv(t->y0, j->dy[c]); tc->y1 = cdiv(t->y1, j->dy[c]);
        for (int r = 0; r <= co->nl; r++) {
            Resolution *rs = tc->res + r;
            int n = co->nl - r, px = co->pp[r] & 15, py = co->pp[r] >> 4;
            rs->x0 = cshift(tc->x0, n); rs->x1 = cshift(tc->x1, n);
            rs->y0 = cshift(tc->y0, n); rs->y1 = cshift(tc->y1, n);
            if (rs->x0 == rs->x1 || rs->y0 == rs->y1) continue;
            rs->px0 = rs->x0 >> px; rs->py0 = rs->y0 >> py;
            rs->nx = cshift(rs->x1, px) - rs->px0; rs->ny = cshift(rs->y1, py) - rs->py0;
            size_t np = (size_t)rs->nx * rs->ny;
            if (np > (j->item_limit - count) / t->layers) return -1;
            count += np * t->layers;
            rs->prec = jalloc(j, np * sizeof(Precinct));
            if (!rs->prec) return -1;
            for (int y = 0; y < rs->ny; y++) for (int x = 0; x < rs->nx; x++)
                for (int b = 0; b < (r ? 3 : 1); b++)
                    if (band_new(j, rs->prec[y * rs->nx + x].band + b, co, tc, r, r ? b + 1 : 0,
                                 x + rs->px0, y + rs->py0, j->prec[c])) return -1;
        }
    }
    if (t->mct) for (int c = 1; c < 3; c++)
        if (j->dx[c] != j->dx[0] || j->dy[c] != j->dy[0] || j->prec[c] != j->prec[0] ||
            t->coding[c].reversible != t->coding[0].reversible) return -1;
    if (count > j->item_limit - j->items) return -1;
    j->items += count;
    t->packets = jalloc(j, count * sizeof(Packet)); t->npackets = count;
    if (!t->packets) return -1;
    size_t at = 0;
    for (int c = 0; c < j->nc; c++) for (int r = 0; r <= t->coding[c].nl; r++) {
        Resolution *rs = &t->comp[c].res[r];
        for (int y = 0; y < rs->ny; y++) for (int x = 0; x < rs->nx; x++) for (int l = 0; l < t->layers; l++) {
            Packet *p = &t->packets[at++];
            p->c = c; p->r = r; p->p = y * rs->nx + x; p->l = l;
        }
    }
    packet_order(j, t);
    t->started = 1; return 0;
}

// A codeword segment ends at each pass (TERMALL), or at the lazy-coding boundaries (D.6). HT: the
// cleanup pass, then the significance propagation and refinement passes together (T.814).
static int seg_capacity(int first, int style) {
    if (style & 64) return first ? 2 : 1;
    if (style & 4) return 1;
    if (!(style & 1)) return 109;
    if (first < 10) return 10 - first;
    return first % 3 == 1 ? 2 : 1;
}
static int numpasses(Bits *b) {
    if (!bits(b, 1)) return 1;
    if (!bits(b, 1)) return 2;
    unsigned n = bits(b, 2); if (n < 3) return 3 + (int)n;
    n = bits(b, 5); if (n < 31) return 6 + (int)n;
    return 37 + (int)bits(b, 7);
}
typedef struct { Segment *s; Block *cb; size_t len; int take; } Contribution;
// A packet that cannot be read: the passes whose data did not arrive are taken back, and the
// segments left without passes dropped; the code-blocks keep what earlier packets brought.
static void trim(Jpx *j, Block *cb) {
    Segment *keep = NULL, *s;
    for (s = cb->first; s; s = s->next) if (s->passes) keep = s;
    s = keep ? keep->next : cb->first;
    if (keep) keep->next = NULL; else cb->first = NULL;
    cb->last = keep;
    while (s) { Segment *next = s->next; jfree(j, s->data); jfree(j, s); s = next; }
}
static int packet(Jpx *j, Tile *t, const Packet *pk, const uint8_t **pos, const uint8_t *end) {
    const uint8_t *p = *pos;
    // SOP "may be used" (A.6.1): a packet with the flag can come with or without one; EPH below "shall"
    if ((t->flags & 2) && (size_t)(end - p) >= 2 && be16(p) == 0xff91) {
        if ((size_t)(end - p) < 6 || be16(p + 2) != 4) return -1;
        p += 6;
    }
    Bits h = {p, end, 0, 0, 0};
    // At most 109 contributions per code-block; bounded dynamically instead of a large stack.
    Contribution *list = NULL; size_t count = 0, cap = 0;
    Precinct *pr = &t->comp[pk->c].res[pk->r].prec[pk->p];
    Block *cur = NULL;
    int ok = 0;
    size_t appended = 0;
    if (bits(&h, 1)) for (int b = 0; b < (pk->r ? 3 : 1); b++) {
        Band *band = pr->band + b;
        for (int y = 0; y < band->ny; y++) for (int x = 0; x < band->nx; x++) {
            Block *cb = cur = band->cb + y * band->nx + x;
            int included = cb->passes ? (int)bits(&h, 1) : tree_read(&band->inc, x, y, pk->l + 1, &h) <= pk->l;
            if (!included) continue;
            if (!cb->passes) {
                cb->zbp = tree_read(&band->zero, x, y, band->mb + 1, &h);
                if (cb->zbp > band->mb) goto done;
            }
            int n = numpasses(&h);
            if (n > 3 * (band->mb - cb->zbp) - 2 - cb->passes) goto done;
            // more HT sets (placeholder passes in a later layer): unsupported; too many passes at once is damage
            if ((t->coding[pk->c].style & 64) && cb->passes + n > 3) { ok = cb->passes ? -2 : 0; goto done; }
            while (bits(&h, 1)) { if (++cb->lblock > 30 || h.error) goto done; }
            while (n > 0) {
                Segment *s = cb->last;
                if (!s || s->passes == s->capacity) {
                    s = jalloc(j, sizeof(*s)); if (!s) goto done;
                    s->first = cb->passes; s->capacity = seg_capacity(cb->passes, t->coding[pk->c].style);
                    if (cb->last) cb->last->next = s; else cb->first = s;
                    cb->last = s;
                }
                int take = imin(n, s->capacity - s->passes), nb = cb->lblock + ilog((unsigned)take);
                size_t bytes = bits(&h, nb);
                if (h.error || nb > 31) goto done;
                if (count == cap) {
                    size_t newcap = cap ? cap * 2 : 32;
                    if (newcap > ITEM_LIMIT) goto done;
                    Contribution *q = jalloc(j, newcap * sizeof(*q)); if (!q) goto done;
                    if (count) memcpy(q, list, count * sizeof(*q)); jfree(j, list); list = q; cap = newcap;
                }
                list[count++] = (Contribution){s, cb, bytes, take};
                s->passes += take; cb->passes += take; n -= take;
            }
        }
    }
    if (h.error) goto done;
    // A header ending in FF has one more stuffed bit even when already byte-aligned.
    if (h.byte == 255) { h.left = 0; bits(&h, 1); if (h.error) goto done; }
    p = h.p;
    if (t->flags & 4) { if ((size_t)(end - p) < 2 || be16(p) != 0xff92) goto done; p += 2; }
    for (size_t i = 0; i < count; i++) {
        if (list[i].len > (size_t)(end - p) || append(j, list[i].s, p, list[i].len)) goto done;
        p += list[i].len; appended++;
    }
    *pos = p; ok = 1;
done:
    if (ok != 1) {
        for (size_t i = appended; i < count; i++) { list[i].s->passes -= list[i].take; list[i].cb->passes -= list[i].take; }
        for (size_t i = appended; i < count; i++) trim(j, list[i].cb);
        if (cur) trim(j, cur);
    }
    jfree(j, list); return ok == 1 ? 0 : ok ? ok : -1;
}

// --- coefficient bit-planes (annex D) --------------------------------------------------------
enum { SIG = 1, NEG = 2, VISIT = 4, REFINE = 8,
       NW = 1 << 4, N = 1 << 5, NE = 1 << 6, W = 1 << 7, E = 1 << 8,
       SW = 1 << 9, S = 1 << 10, SE = 1 << 11, NEIGHBOURS = 0xff0, BELOW = SW | S | SE };

// D.1's significance contexts, indexed by the eight cached neighbour significance bits.
// Rows: LL/LH, HL (horizontal/vertical exchanged), HH. A significance transition updates
// its eight neighbours once, instead of fetching all eight states on every coding pass.
static const uint8_t zc_lut[3][256] = {
    {
        0,1,3,3,1,2,3,3,5,6,7,7,6,6,7,7,5,6,7,7,6,6,7,7,8,8,8,8,8,8,8,8,
        1,2,3,3,2,2,3,3,6,6,7,7,6,6,7,7,6,6,7,7,6,6,7,7,8,8,8,8,8,8,8,8,
        3,3,4,4,3,3,4,4,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,8,8,8,8,8,8,8,8,
        3,3,4,4,3,3,4,4,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,8,8,8,8,8,8,8,8,
        1,2,3,3,2,2,3,3,6,6,7,7,6,6,7,7,6,6,7,7,6,6,7,7,8,8,8,8,8,8,8,8,
        2,2,3,3,2,2,3,3,6,6,7,7,6,6,7,7,6,6,7,7,6,6,7,7,8,8,8,8,8,8,8,8,
        3,3,4,4,3,3,4,4,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,8,8,8,8,8,8,8,8,
        3,3,4,4,3,3,4,4,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,8,8,8,8,8,8,8,8,
    },
    {
        0,1,5,6,1,2,6,6,3,3,7,7,3,3,7,7,3,3,7,7,3,3,7,7,4,4,7,7,4,4,7,7,
        1,2,6,6,2,2,6,6,3,3,7,7,3,3,7,7,3,3,7,7,3,3,7,7,4,4,7,7,4,4,7,7,
        5,6,8,8,6,6,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,
        6,6,8,8,6,6,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,
        1,2,6,6,2,2,6,6,3,3,7,7,3,3,7,7,3,3,7,7,3,3,7,7,4,4,7,7,4,4,7,7,
        2,2,6,6,2,2,6,6,3,3,7,7,3,3,7,7,3,3,7,7,3,3,7,7,4,4,7,7,4,4,7,7,
        6,6,8,8,6,6,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,
        6,6,8,8,6,6,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,7,7,8,8,
    },
    {
        0,3,1,4,3,6,4,7,1,4,2,5,4,7,5,7,1,4,2,5,4,7,5,7,2,5,2,5,5,7,5,7,
        3,6,4,7,6,8,7,8,4,7,5,7,7,8,7,8,4,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,
        1,4,2,5,4,7,5,7,2,5,2,5,5,7,5,7,2,5,2,5,5,7,5,7,2,5,2,5,5,7,5,7,
        4,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,
        3,6,4,7,6,8,7,8,4,7,5,7,7,8,7,8,4,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,
        6,8,7,8,8,8,8,8,7,8,7,8,8,8,8,8,7,8,7,8,8,8,8,8,7,8,7,8,8,8,8,8,
        4,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,5,7,5,7,7,8,7,8,
        7,8,7,8,8,8,8,8,7,8,7,8,8,8,8,8,7,8,7,8,8,8,8,8,7,8,7,8,8,8,8,8,
    },
};
typedef struct {
    int w, h, stride, causal, raw;
    uint16_t *state; uint8_t cx[19]; const uint8_t *zc; uint32_t *mag;
    Mq mq; Bits rb;
} Coeff;
static unsigned neighbours(const Coeff *c, int k, int y) {
    unsigned flags = c->state[k];
    if (c->causal && (y & 3) == 3) flags &= ~BELOW;
    return (flags & NEIGHBOURS) >> 4;
}
static int zcontext(const Coeff *c, int x, int y) {
    return c->zc[neighbours(c, (y + 1) * c->stride + x + 1, y)];
}
static int sign_contrib(uint16_t s) { return s & SIG ? (s & NEG ? -1 : 1) : 0; }
static int decision(Coeff *c, int cx) {
    if (!c->raw) return mq_bit(&c->mq, c->cx + cx);
    Bits *b = &c->rb;
    if (!b->left) {
        b->left = b->byte == 255 ? 7 : 8;
        // D.6 permits truncating a raw segment's trailing FF bytes, just as MQ does.
        if (b->p != b->end) {
            b->byte = *b->p++;
            if (b->left == 7 && (b->byte & 128)) b->error = 1;
        } else b->byte = 255;
    }
    return (b->byte >> --b->left) & 1;
}
static void significant(Coeff *c, int x, int y, int bp) {
    int k = (y + 1) * c->stride + x + 1, s;
    if (c->raw) s = decision(c, 0);
    else {
        int h = sign_contrib(c->state[k - 1]) + sign_contrib(c->state[k + 1]);
        int v = sign_contrib(c->state[k - c->stride]);
        if (!(c->causal && (y & 3) == 3)) v += sign_contrib(c->state[k + c->stride]);
        h = imax(-1, imin(1, h)); v = imax(-1, imin(1, v));
        int flip = h < 0 || (!h && v < 0);
        if (flip) { h = -h; v = -v; }
        int cx = h ? (v < 0 ? 11 : v ? 13 : 12) : v ? 10 : 9;
        s = mq_bit(&c->mq, c->cx + cx) ^ flip;
    }
    c->state[k] |= (uint16_t)(SIG | (s ? NEG : 0));
    int stride = c->stride;
    c->state[k - stride - 1] |= SE; c->state[k - stride] |= S; c->state[k - stride + 1] |= SW;
    c->state[k - 1] |= E; c->state[k + 1] |= W;
    c->state[k + stride - 1] |= NE; c->state[k + stride] |= N; c->state[k + stride + 1] |= NW;
    c->mag[k] = 3u << bp;   // twice the magnitude, with the unknown suffix at its midpoint
}
// --- HTJ2K code-blocks (ITU-T T.814): ported from OpenJPH's 32-bit block decoder -----------------
// (ojph_block_decoder32.cpp; the tables are those its ojph_block_common.cpp builds.) The readers here
// take a byte at a time, with the same bit order and unstuffing as OpenJPH's word-wise ones.
// VLC tables: index (context << 7 | 7 bits of codeword); entry: e_k << 12 | e_1 << 8 | rho << 4 |
// u_off << 3 | codeword length. UVLC tables: index (mode << 6 | 6 bits); entry: u1 << 13 | u0 << 10 |
// quad 0's suffix length << 7 | total suffix length << 3 | total prefix length.
static const uint16_t VLC0[1024] = {
    0x0023,0x00a5,0x0043,0x0066,0x0083,0xa8ee,0x0014,0xd8df,0x0023,0x10be,0x0043,0xf5ff,0x0083,0x207e,0x0055,0x515f,
    0x0023,0x0035,0x0043,0x444e,0x0083,0xc4ce,0x0014,0xcccf,0x0023,0xe2fe,0x0043,0x99ff,0x0083,0x0096,0x00c5,0x313f,
    0x0023,0x00a5,0x0043,0x445e,0x0083,0xc8ce,0x0014,0x11df,0x0023,0xf4fe,0x0043,0xfcff,0x0083,0x009e,0x0055,0x0077,
    0x0023,0x0035,0x0043,0xf1ff,0x0083,0x88ae,0x0014,0x00b7,0x0023,0xf8fe,0x0043,0xe4ef,0x0083,0x888e,0x00c5,0x111f,
    0x0023,0x00a5,0x0043,0x0066,0x0083,0xa8ee,0x0014,0x54df,0x0023,0x10be,0x0043,0x22ef,0x0083,0x207e,0x0055,0x227f,
    0x0023,0x0035,0x0043,0x444e,0x0083,0xc4ce,0x0014,0x11bf,0x0023,0xe2fe,0x0043,0x00f7,0x0083,0x0096,0x00c5,0x223f,
    0x0023,0x00a5,0x0043,0x445e,0x0083,0xc8ce,0x0014,0x00d7,0x0023,0xf4fe,0x0043,0xbaff,0x0083,0x009e,0x0055,0x006f,
    0x0023,0x0035,0x0043,0xe6ff,0x0083,0x88ae,0x0014,0xa2af,0x0023,0xf8fe,0x0043,0x00e7,0x0083,0x888e,0x00c5,0x222f,
    0x0002,0x00c5,0x0084,0x207e,0x0002,0xc4ce,0x0024,0x00f7,0x0002,0xa2fe,0x0044,0x0056,0x0002,0x009e,0x0014,0x00d7,
    0x0002,0x10be,0x0084,0x0066,0x0002,0x88ae,0x0024,0x11df,0x0002,0xa8ee,0x0044,0x0036,0x0002,0x888e,0x0014,0x111f,
    0x0002,0x00c5,0x0084,0x006e,0x0002,0x88ce,0x0024,0x88ff,0x0002,0xb8fe,0x0044,0x444e,0x0002,0x0096,0x0014,0x00b7,
    0x0002,0xe4fe,0x0084,0x445e,0x0002,0x00a6,0x0024,0x00e7,0x0002,0x54de,0x0044,0x222e,0x0002,0x003e,0x0014,0x0077,
    0x0002,0x00c5,0x0084,0x207e,0x0002,0xc4ce,0x0024,0xf1ff,0x0002,0xa2fe,0x0044,0x0056,0x0002,0x009e,0x0014,0x11bf,
    0x0002,0x10be,0x0084,0x0066,0x0002,0x88ae,0x0024,0x22ef,0x0002,0xa8ee,0x0044,0x0036,0x0002,0x888e,0x0014,0x227f,
    0x0002,0x00c5,0x0084,0x006e,0x0002,0x88ce,0x0024,0xe4ef,0x0002,0xb8fe,0x0044,0x444e,0x0002,0x0096,0x0014,0xa2af,
    0x0002,0xe4fe,0x0084,0x445e,0x0002,0x00a6,0x0024,0xd8df,0x0002,0x54de,0x0044,0x222e,0x0002,0x003e,0x0014,0x515f,
    0x0002,0x0055,0x0084,0x0066,0x0002,0x88de,0x0024,0x32ff,0x0002,0x11fe,0x0044,0x444e,0x0002,0x00ae,0x0014,0x00b7,
    0x0002,0x317e,0x0084,0x515e,0x0002,0x00c6,0x0024,0x00d7,0x0002,0x20ee,0x0044,0x111e,0x0002,0x009e,0x0014,0x0077,
    0x0002,0x0055,0x0084,0x545e,0x0002,0x44ce,0x0024,0x00e7,0x0002,0xf1fe,0x0044,0x0036,0x0002,0x00a6,0x0014,0x555f,
    0x0002,0x74fe,0x0084,0x113e,0x0002,0x20be,0x0024,0x747f,0x0002,0xc4de,0x0044,0xf8ff,0x0002,0x0096,0x0014,0x222f,
    0x0002,0x0055,0x0084,0x0066,0x0002,0x88de,0x0024,0x00f7,0x0002,0x11fe,0x0044,0x444e,0x0002,0x00ae,0x0014,0x888f,
    0x0002,0x317e,0x0084,0x515e,0x0002,0x00c6,0x0024,0xc8cf,0x0002,0x20ee,0x0044,0x111e,0x0002,0x009e,0x0014,0x006f,
    0x0002,0x0055,0x0084,0x545e,0x0002,0x44ce,0x0024,0xd1df,0x0002,0xf1fe,0x0044,0x0036,0x0002,0x00a6,0x0014,0x227f,
    0x0002,0x74fe,0x0084,0x113e,0x0002,0x20be,0x0024,0x22bf,0x0002,0xc4de,0x0044,0x22ef,0x0002,0x0096,0x0014,0x323f,
    0x0003,0xd4de,0xf4fd,0xfcff,0x0014,0x113e,0x0055,0x888f,0x0003,0x32be,0x0085,0x00e7,0x0025,0x515e,0xaafe,0x727f,
    0x0003,0x44ce,0xf8fd,0x44ef,0x0014,0x647e,0x0045,0xa2af,0x0003,0x00a6,0x555d,0x99df,0xf1fd,0x0036,0xf5fe,0x626f,
    0x0003,0xd1de,0xf4fd,0xe6ff,0x0014,0x717e,0x0055,0xb1bf,0x0003,0x88ae,0x0085,0xd5df,0x0025,0x444e,0xf2fe,0x667f,
    0x0003,0x00c6,0xf8fd,0xe2ef,0x0014,0x545e,0x0045,0x119f,0x0003,0x0096,0x555d,0xc8cf,0xf1fd,0x111e,0xc8ee,0x0067,
    0x0003,0xd4de,0xf4fd,0xf3ff,0x0014,0x113e,0x0055,0x11bf,0x0003,0x32be,0x0085,0xd8df,0x0025,0x515e,0xaafe,0x222f,
    0x0003,0x44ce,0xf8fd,0x00f7,0x0014,0x647e,0x0045,0x989f,0x0003,0x00a6,0x555d,0x00d7,0xf1fd,0x0036,0xf5fe,0x446f,
    0x0003,0xd1de,0xf4fd,0xb9ff,0x0014,0x717e,0x0055,0x00b7,0x0003,0x88ae,0x0085,0xdcdf,0x0025,0x444e,0xf2fe,0x0077,
    0x0003,0x00c6,0xf8fd,0xe4ef,0x0014,0x545e,0x0045,0x737f,0x0003,0x0096,0x555d,0xb8bf,0xf1fd,0x111e,0xc8ee,0x323f,
    0x0002,0x00a5,0x0084,0x407e,0x0002,0x10de,0x0024,0x11df,0x0002,0x72fe,0x0044,0x0056,0x0002,0xa8ae,0x0014,0xb2bf,
    0x0002,0x0096,0x0084,0x0066,0x0002,0x00c6,0x0024,0x00e7,0x0002,0xc8ee,0x0044,0x222e,0x0002,0x888e,0x0014,0x0077,
    0x0002,0x00a5,0x0084,0x006e,0x0002,0x88ce,0x0024,0x00f7,0x0002,0x91fe,0x0044,0x0036,0x0002,0xa2ae,0x0014,0xaaaf,
    0x0002,0xb8fe,0x0084,0x005e,0x0002,0x00be,0x0024,0xc4cf,0x0002,0x44ee,0x0044,0xf4ff,0x0002,0x223e,0x0014,0x111f,
    0x0002,0x00a5,0x0084,0x407e,0x0002,0x10de,0x0024,0x99ff,0x0002,0x72fe,0x0044,0x0056,0x0002,0xa8ae,0x0014,0x00b7,
    0x0002,0x0096,0x0084,0x0066,0x0002,0x00c6,0x0024,0x00d7,0x0002,0xc8ee,0x0044,0x222e,0x0002,0x888e,0x0014,0x444f,
    0x0002,0x00a5,0x0084,0x006e,0x0002,0x88ce,0x0024,0xe2ef,0x0002,0x91fe,0x0044,0x0036,0x0002,0xa2ae,0x0014,0x447f,
    0x0002,0xb8fe,0x0084,0x005e,0x0002,0x00be,0x0024,0x009f,0x0002,0x44ee,0x0044,0x76ff,0x0002,0x223e,0x0014,0x313f,
    0x0003,0x00c6,0x0085,0xd9ff,0xf2fd,0x647e,0xf1fe,0x99bf,0x0003,0xa2ae,0x0025,0x66ef,0xf4fd,0x0056,0xe2ee,0x737f,
    0x0003,0x98be,0x0045,0x00f7,0xf8fd,0x0066,0x76fe,0x889f,0x0003,0x888e,0x0015,0xd5df,0x00a5,0x222e,0x98de,0x444f,
    0x0003,0xb2be,0x0085,0xfcff,0xf2fd,0x226e,0x0096,0x00b7,0x0003,0xaaae,0x0025,0xd1df,0xf4fd,0x0036,0xd4de,0x646f,
    0x0003,0xa8ae,0x0045,0xeaef,0xf8fd,0x445e,0xe8ee,0x717f,0x0003,0x323e,0x0015,0xc4cf,0x00a5,0xfaff,0x88ce,0x313f,
    0x0003,0x00c6,0x0085,0x77ff,0xf2fd,0x647e,0xf1fe,0xb3bf,0x0003,0xa2ae,0x0025,0x00e7,0xf4fd,0x0056,0xe2ee,0x0077,
    0x0003,0x98be,0x0045,0xe4ef,0xf8fd,0x0066,0x76fe,0x667f,0x0003,0x888e,0x0015,0x00d7,0x00a5,0x222e,0x98de,0x333f,
    0x0003,0xb2be,0x0085,0x75ff,0xf2fd,0x226e,0x0096,0x919f,0x0003,0xaaae,0x0025,0x99df,0xf4fd,0x0036,0xd4de,0x515f,
    0x0003,0xa8ae,0x0045,0xecef,0xf8fd,0x445e,0xe8ee,0x727f,0x0003,0x323e,0x0015,0xb1bf,0x00a5,0xf3ff,0x88ce,0x111f,
    0x0003,0x54de,0xf2fd,0x111e,0x0014,0x647e,0xf8fe,0xcccf,0x0003,0x91be,0x0045,0x22ef,0x0025,0x222e,0xf3fe,0x888f,
    0x0003,0x00c6,0x0085,0x00f7,0x0014,0x115e,0xfcfe,0xa8af,0x0003,0x00a6,0x0035,0xc8df,0xf1fd,0x313e,0x66fe,0x646f,
    0x0003,0xc8ce,0xf2fd,0xf5ff,0x0014,0x0066,0xf4fe,0xbabf,0x0003,0x22ae,0x0045,0x00e7,0x0025,0x323e,0xeafe,0x737f,
    0x0003,0xb2be,0x0085,0x55df,0x0014,0x0056,0x717e,0x119f,0x0003,0x0096,0x0035,0xc4cf,0xf1fd,0x333e,0xe8ee,0x444f,
    0x0003,0x54de,0xf2fd,0x111e,0x0014,0x647e,0xf8fe,0x99bf,0x0003,0x91be,0x0045,0xe2ef,0x0025,0x222e,0xf3fe,0x667f,
    0x0003,0x00c6,0x0085,0xe4ef,0x0014,0x115e,0xfcfe,0x989f,0x0003,0x00a6,0x0035,0x00d7,0xf1fd,0x313e,0x66fe,0x226f,
    0x0003,0xc8ce,0xf2fd,0xb9ff,0x0014,0x0066,0xf4fe,0x00b7,0x0003,0x22ae,0x0045,0xd1df,0x0025,0x323e,0xeafe,0x0077,
    0x0003,0xb2be,0x0085,0xecef,0x0014,0x0056,0x717e,0x727f,0x0003,0x0096,0x0035,0xb8bf,0xf1fd,0x333e,0xe8ee,0x545f,
    0xf1fc,0xd1de,0xfafd,0x00d7,0xf8fc,0x0016,0xfffd,0x747f,0xf4fc,0x717e,0xf3fd,0xb3bf,0xf2fc,0xeaef,0xe8ee,0x444f,
    0xf1fc,0x22ae,0x0005,0xb8bf,0xf8fc,0x00f7,0xfcfe,0x0077,0xf4fc,0x115e,0xf5fd,0x757f,0xf2fc,0xd8df,0xe2ee,0x333f,
    0xf1fc,0xb2be,0xfafd,0x88cf,0xf8fc,0xfbff,0xfffd,0x737f,0xf4fc,0x006e,0xf3fd,0x00b7,0xf2fc,0x66ef,0xf9fe,0x313f,
    0xf1fc,0x009e,0x0005,0xbabf,0xf8fc,0xfdff,0xf6fe,0x0067,0xf4fc,0x0026,0xf5fd,0x888f,0xf2fc,0xdcdf,0xd4de,0x222f,
    0xf1fc,0xd1de,0xfafd,0xc4cf,0xf8fc,0x0016,0xfffd,0x727f,0xf4fc,0x717e,0xf3fd,0x99bf,0xf2fc,0xecef,0xe8ee,0x0047,
    0xf1fc,0x22ae,0x0005,0x00a7,0xf8fc,0xf7ff,0xfcfe,0x0057,0xf4fc,0x115e,0xf5fd,0x0097,0xf2fc,0xd5df,0xe2ee,0x0037,
    0xf1fc,0xb2be,0xfafd,0x00c7,0xf8fc,0xfeff,0xfffd,0x667f,0xf4fc,0x006e,0xf3fd,0xa8af,0xf2fc,0x00e7,0xf9fe,0x323f,
    0xf1fc,0x009e,0x0005,0xb1bf,0xf8fc,0xe4ef,0xf6fe,0x545f,0xf4fc,0x0026,0xf5fd,0x0087,0xf2fc,0x99df,0xd4de,0x111f,
};
static const uint16_t VLC1[1024] = {
    0x0013,0x0065,0x0043,0x00de,0x0083,0x888d,0x0023,0x444e,0x0013,0x00a5,0x0043,0x88ae,0x0083,0x0035,0x0023,0x00d7,
    0x0013,0x00c5,0x0043,0x009e,0x0083,0x0055,0x0023,0x222e,0x0013,0x0095,0x0043,0x007e,0x0083,0x10fe,0x0023,0x0077,
    0x0013,0x0065,0x0043,0x88ce,0x0083,0x888d,0x0023,0x111e,0x0013,0x00a5,0x0043,0x005e,0x0083,0x0035,0x0023,0x00e7,
    0x0013,0x00c5,0x0043,0x00be,0x0083,0x0055,0x0023,0x11ff,0x0013,0x0095,0x0043,0x003e,0x0083,0x40ee,0x0023,0xa2af,
    0x0013,0x0065,0x0043,0x00de,0x0083,0x888d,0x0023,0x444e,0x0013,0x00a5,0x0043,0x88ae,0x0083,0x0035,0x0023,0x44ef,
    0x0013,0x00c5,0x0043,0x009e,0x0083,0x0055,0x0023,0x222e,0x0013,0x0095,0x0043,0x007e,0x0083,0x10fe,0x0023,0x00b7,
    0x0013,0x0065,0x0043,0x88ce,0x0083,0x888d,0x0023,0x111e,0x0013,0x00a5,0x0043,0x005e,0x0083,0x0035,0x0023,0xc4cf,
    0x0013,0x00c5,0x0043,0x00be,0x0083,0x0055,0x0023,0x00f7,0x0013,0x0095,0x0043,0x003e,0x0083,0x40ee,0x0023,0x006f,
    0x0001,0x0084,0x0001,0x0056,0x0001,0x0014,0x0001,0x00d7,0x0001,0x0024,0x0001,0x0096,0x0001,0x0045,0x0001,0x0077,
    0x0001,0x0084,0x0001,0x00c6,0x0001,0x0014,0x0001,0x888f,0x0001,0x0024,0x0001,0x00f7,0x0001,0x0035,0x0001,0x222f,
    0x0001,0x0084,0x0001,0x40fe,0x0001,0x0014,0x0001,0x00b7,0x0001,0x0024,0x0001,0x00bf,0x0001,0x0045,0x0001,0x0067,
    0x0001,0x0084,0x0001,0x00a6,0x0001,0x0014,0x0001,0x444f,0x0001,0x0024,0x0001,0x00e7,0x0001,0x0035,0x0001,0x113f,
    0x0001,0x0084,0x0001,0x0056,0x0001,0x0014,0x0001,0x00cf,0x0001,0x0024,0x0001,0x0096,0x0001,0x0045,0x0001,0x006f,
    0x0001,0x0084,0x0001,0x00c6,0x0001,0x0014,0x0001,0x009f,0x0001,0x0024,0x0001,0x00ef,0x0001,0x0035,0x0001,0x323f,
    0x0001,0x0084,0x0001,0x40fe,0x0001,0x0014,0x0001,0x00af,0x0001,0x0024,0x0001,0x44ff,0x0001,0x0045,0x0001,0x005f,
    0x0001,0x0084,0x0001,0x00a6,0x0001,0x0014,0x0001,0x007f,0x0001,0x0024,0x0001,0x00df,0x0001,0x0035,0x0001,0x111f,
    0x0001,0x0024,0x0001,0x0056,0x0001,0x0085,0x0001,0x00bf,0x0001,0x0014,0x0001,0x00f7,0x0001,0x00c6,0x0001,0x0077,
    0x0001,0x0024,0x0001,0xf8ff,0x0001,0x0045,0x0001,0x007f,0x0001,0x0014,0x0001,0x00df,0x0001,0x00a6,0x0001,0x313f,
    0x0001,0x0024,0x0001,0x222e,0x0001,0x0085,0x0001,0x00b7,0x0001,0x0014,0x0001,0x44ef,0x0001,0xa2ae,0x0001,0x0067,
    0x0001,0x0024,0x0001,0x51ff,0x0001,0x0045,0x0001,0x0097,0x0001,0x0014,0x0001,0x00cf,0x0001,0x0036,0x0001,0x223f,
    0x0001,0x0024,0x0001,0x0056,0x0001,0x0085,0x0001,0xb2bf,0x0001,0x0014,0x0001,0x40ef,0x0001,0x00c6,0x0001,0x006f,
    0x0001,0x0024,0x0001,0x72ff,0x0001,0x0045,0x0001,0x009f,0x0001,0x0014,0x0001,0x00d7,0x0001,0x00a6,0x0001,0x444f,
    0x0001,0x0024,0x0001,0x222e,0x0001,0x0085,0x0001,0xa8af,0x0001,0x0014,0x0001,0x00e7,0x0001,0xa2ae,0x0001,0x005f,
    0x0001,0x0024,0x0001,0x44ff,0x0001,0x0045,0x0001,0x888f,0x0001,0x0014,0x0001,0xaaaf,0x0001,0x0036,0x0001,0x111f,
    0x0002,0xf8fe,0x0024,0x0056,0x0002,0x00b6,0x0085,0x66ff,0x0002,0x00ce,0x0014,0x111e,0x0002,0x0096,0x0035,0xa8af,
    0x0002,0x00f6,0x0024,0x313e,0x0002,0x00a6,0x0045,0xb3bf,0x0002,0xb2be,0x0014,0xf5ff,0x0002,0x0066,0x517e,0x545f,
    0x0002,0xf2fe,0x0024,0x222e,0x0002,0x22ae,0x0085,0x44ef,0x0002,0x00c6,0x0014,0xf4ff,0x0002,0x0076,0x0035,0x447f,
    0x0002,0x40de,0x0024,0x323e,0x0002,0x009e,0x0045,0x00d7,0x0002,0x88be,0x0014,0xfaff,0x0002,0x115e,0xf1fe,0x444f,
    0x0002,0xf8fe,0x0024,0x0056,0x0002,0x00b6,0x0085,0xc8ef,0x0002,0x00ce,0x0014,0x111e,0x0002,0x0096,0x0035,0x888f,
    0x0002,0x00f6,0x0024,0x313e,0x0002,0x00a6,0x0045,0x44df,0x0002,0xb2be,0x0014,0xa8ff,0x0002,0x0066,0x517e,0x006f,
    0x0002,0xf2fe,0x0024,0x222e,0x0002,0x22ae,0x0085,0x00e7,0x0002,0x00c6,0x0014,0xe2ef,0x0002,0x0076,0x0035,0x727f,
    0x0002,0x40de,0x0024,0x323e,0x0002,0x009e,0x0045,0xb1bf,0x0002,0x88be,0x0014,0x73ff,0x0002,0x115e,0xf1fe,0x333f,
    0x0001,0x0084,0x0001,0x20ee,0x0001,0x00c5,0x0001,0xc4cf,0x0001,0x0044,0x0001,0x32ff,0x0001,0x0015,0x0001,0x888f,
    0x0001,0x0084,0x0001,0x0066,0x0001,0x0025,0x0001,0x00af,0x0001,0x0044,0x0001,0x22ef,0x0001,0x00a6,0x0001,0x005f,
    0x0001,0x0084,0x0001,0x444e,0x0001,0x00c5,0x0001,0xcccf,0x0001,0x0044,0x0001,0x00f7,0x0001,0x0015,0x0001,0x006f,
    0x0001,0x0084,0x0001,0x0056,0x0001,0x0025,0x0001,0x009f,0x0001,0x0044,0x0001,0x00df,0x0001,0x30fe,0x0001,0x222f,
    0x0001,0x0084,0x0001,0x20ee,0x0001,0x00c5,0x0001,0xc8cf,0x0001,0x0044,0x0001,0x11ff,0x0001,0x0015,0x0001,0x0077,
    0x0001,0x0084,0x0001,0x0066,0x0001,0x0025,0x0001,0x007f,0x0001,0x0044,0x0001,0x00e7,0x0001,0x00a6,0x0001,0x0037,
    0x0001,0x0084,0x0001,0x444e,0x0001,0x00c5,0x0001,0x00b7,0x0001,0x0044,0x0001,0x00bf,0x0001,0x0015,0x0001,0x003f,
    0x0001,0x0084,0x0001,0x0056,0x0001,0x0025,0x0001,0x0097,0x0001,0x0044,0x0001,0x00d7,0x0001,0x30fe,0x0001,0x111f,
    0x0002,0xa8ee,0x0044,0x888e,0x0002,0x00d6,0x00c5,0xf3ff,0x0002,0xfcfe,0x0025,0x003e,0x0002,0x00b6,0x0055,0xd8df,
    0x0002,0xf8fe,0x0044,0x0066,0x0002,0x207e,0x0085,0x99ff,0x0002,0x00e6,0x00f5,0x0036,0x0002,0x00a6,0x0015,0x009f,
    0x0002,0xf2fe,0x0044,0x0076,0x0002,0x44ce,0x00c5,0x76ff,0x0002,0xf1fe,0x0025,0x444e,0x0002,0x00ae,0x0055,0xc8cf,
    0x0002,0xf4fe,0x0044,0x445e,0x0002,0x10be,0x0085,0xe4ef,0x0002,0x54de,0x00f5,0x111e,0x0002,0x0096,0x0015,0x222f,
    0x0002,0xa8ee,0x0044,0x888e,0x0002,0x00d6,0x00c5,0xfaff,0x0002,0xfcfe,0x0025,0x003e,0x0002,0x00b6,0x0055,0x11bf,
    0x0002,0xf8fe,0x0044,0x0066,0x0002,0x207e,0x0085,0x22ef,0x0002,0x00e6,0x00f5,0x0036,0x0002,0x00a6,0x0015,0x227f,
    0x0002,0xf2fe,0x0044,0x0076,0x0002,0x44ce,0x00c5,0xd5ff,0x0002,0xf1fe,0x0025,0x444e,0x0002,0x00ae,0x0055,0x006f,
    0x0002,0xf4fe,0x0044,0x445e,0x0002,0x10be,0x0085,0x11df,0x0002,0x54de,0x00f5,0x111e,0x0002,0x0096,0x0015,0x515f,
    0x0003,0x00f6,0x0014,0x111e,0x0044,0x888e,0x00a5,0xd4df,0x0003,0xa2ae,0x0055,0x76ff,0x0024,0x223e,0x00b6,0xaaaf,
    0x0003,0x00e6,0x0014,0xf5ff,0x0044,0x0066,0x0085,0xcccf,0x0003,0x009e,0x00c5,0x44ef,0x0024,0x0036,0xf8fe,0x317f,
    0x0003,0xe8ee,0x0014,0xf1ff,0x0044,0x0076,0x00a5,0xc4cf,0x0003,0x227e,0x0055,0xd1df,0x0024,0x444e,0xf4fe,0x515f,
    0x0003,0x00d6,0x0014,0xe2ef,0x0044,0x445e,0x0085,0x22bf,0x0003,0x0096,0x00c5,0xc8df,0x0024,0x222e,0xf2fe,0x226f,
    0x0003,0x00f6,0x0014,0x111e,0x0044,0x888e,0x00a5,0xb1bf,0x0003,0xa2ae,0x0055,0x33ff,0x0024,0x223e,0x00b6,0xa8af,
    0x0003,0x00e6,0x0014,0xb9ff,0x0044,0x0066,0x0085,0xa8bf,0x0003,0x009e,0x00c5,0xe4ef,0x0024,0x0036,0xf8fe,0x646f,
    0x0003,0xe8ee,0x0014,0xfcff,0x0044,0x0076,0x00a5,0xc8cf,0x0003,0x227e,0x0055,0xeaef,0x0024,0x444e,0xf4fe,0x747f,
    0x0003,0x00d6,0x0014,0xfaff,0x0044,0x445e,0x0085,0xb2bf,0x0003,0x0096,0x00c5,0x44df,0x0024,0x222e,0xf2fe,0x313f,
    0x00f3,0xfafe,0xf1fd,0x0036,0x0004,0x32be,0x0075,0x11df,0x00f3,0x54de,0xf2fd,0xe4ef,0x00d5,0x717e,0xfcfe,0x737f,
    0x00f3,0xf3fe,0xf8fd,0x111e,0x0004,0x0096,0x0055,0xb1bf,0x00f3,0x00ce,0x00b5,0xd8df,0xf4fd,0x0066,0xb9fe,0x545f,
    0x00f3,0x76fe,0xf1fd,0x0026,0x0004,0x00a6,0x0075,0x009f,0x00f3,0x00ae,0xf2fd,0xf7ff,0x00d5,0x0046,0xf5fe,0x747f,
    0x00f3,0x00e6,0xf8fd,0x0016,0x0004,0x0086,0x0055,0x888f,0x00f3,0x00c6,0x00b5,0xe2ef,0xf4fd,0x115e,0xa8ee,0x113f,
    0x00f3,0xfafe,0xf1fd,0x0036,0x0004,0x32be,0x0075,0xd1df,0x00f3,0x54de,0xf2fd,0xfbff,0x00d5,0x717e,0xfcfe,0x447f,
    0x00f3,0xf3fe,0xf8fd,0x111e,0x0004,0x0096,0x0055,0x727f,0x00f3,0x00ce,0x00b5,0x22ef,0xf4fd,0x0066,0xb9fe,0x444f,
    0x00f3,0x76fe,0xf1fd,0x0026,0x0004,0x00a6,0x0075,0x11bf,0x00f3,0x00ae,0xf2fd,0xffff,0x00d5,0x0046,0xf5fe,0x323f,
    0x00f3,0x00e6,0xf8fd,0x0016,0x0004,0x0086,0x0055,0x006f,0x00f3,0x00c6,0x00b5,0xb8bf,0xf4fd,0x115e,0xa8ee,0x222f,
};
static const uint16_t UVLC0[320] = {
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0x36ac,0xa42c,0xa82d,0x2402,0x2c8c,0x4403,0x2803,0x2402,0x56ac,0x640c,0x4804,0x2402,0x4c8c,0x4403,0x2803,0x2402,
    0x36ac,0xa42c,0x680d,0x2402,0x2c8c,0x4403,0x2803,0x2402,0x56ac,0x640c,0x4804,0x2402,0x4c8c,0x4403,0x2803,0x2402,
    0x36ac,0xa42c,0xa82d,0x2402,0x2c8c,0x4403,0x2803,0x2402,0x56ac,0x640c,0x4804,0x2402,0x4c8c,0x4403,0x2803,0x2402,
    0x36ac,0xa42c,0x680d,0x2402,0x2c8c,0x4403,0x2803,0x2402,0x56ac,0x640c,0x4804,0x2402,0x4c8c,0x4403,0x2803,0x2402,
    0xfed6,0xec2c,0xf02d,0x6c02,0xf4b6,0x8c03,0x7003,0x6c02,0x7eac,0xac0c,0x9004,0x6c02,0x748c,0x8c03,0x7003,0x6c02,
    0x9ead,0xec2c,0xb00d,0x6c02,0x948d,0x8c03,0x7003,0x6c02,0x7eac,0xac0c,0x9004,0x6c02,0x748c,0x8c03,0x7003,0x6c02,
    0xbeb6,0xec2c,0xf02d,0x6c02,0xb496,0x8c03,0x7003,0x6c02,0x7eac,0xac0c,0x9004,0x6c02,0x748c,0x8c03,0x7003,0x6c02,
    0x9ead,0xec2c,0xb00d,0x6c02,0x948d,0x8c03,0x7003,0x6c02,0x7eac,0xac0c,0x9004,0x6c02,0x748c,0x8c03,0x7003,0x6c02,
};
static const uint16_t UVLC1[256] = {
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,0x16ab,0x0401,0x0802,0x0401,0x0c8b,0x0401,0x0802,0x0401,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,0xa02b,0x2001,0x4002,0x2001,0x600b,0x2001,0x4002,0x2001,
    0xb6d6,0xa42c,0xa82d,0x2402,0xacb6,0x4403,0x2803,0x2402,0x36ac,0x640c,0x4804,0x2402,0x2c8c,0x4403,0x2803,0x2402,
    0x56ad,0xa42c,0x680d,0x2402,0x4c8d,0x4403,0x2803,0x2402,0x36ac,0x640c,0x4804,0x2402,0x2c8c,0x4403,0x2803,0x2402,
    0x76b6,0xa42c,0xa82d,0x2402,0x6c96,0x4403,0x2803,0x2402,0x36ac,0x640c,0x4804,0x2402,0x2c8c,0x4403,0x2803,0x2402,
    0x56ad,0xa42c,0x680d,0x2402,0x4c8d,0x4403,0x2803,0x2402,0x36ac,0x640c,0x4804,0x2402,0x2c8c,0x4403,0x2803,0x2402,
};

typedef struct { const uint8_t *p; int size; uint64_t tmp; int bits, unstuff; uint8_t fill; } HtFwd;   // LSB first
static void ht_fwd_init(HtFwd *r, const uint8_t *p, int size, uint8_t fill) { *r = (HtFwd){p, size, 0, 0, 0, fill}; }
static uint32_t ht_fwd_fetch(HtFwd *r) {
    while (r->bits < 32) {
        uint64_t d = r->size > 0 ? *r->p++ : r->fill;
        if (r->size > 0) r->size--;
        r->tmp |= d << r->bits;
        r->bits += 8 - r->unstuff;   // (after an FF the next byte's top bit is a stuffed 0)
        r->unstuff = d == 0xff;
    }
    return (uint32_t)r->tmp;
}
static void ht_fwd_advance(HtFwd *r, int n) { r->tmp >>= n; r->bits -= n; }

typedef struct { const uint8_t *p; int size; uint64_t tmp; int bits, unstuff; } HtRev;   // backwards, LSB first
static uint32_t ht_rev_fetch(HtRev *r) {
    while (r->bits < 32) {
        uint64_t d = 0;
        if (r->size > 0) { d = *r->p--; r->size--; }
        r->tmp |= d << r->bits;
        r->bits += 8 - (r->unstuff && (d & 0x7f) == 0x7f);   // (after a byte above 8F, one of 7F / FF has 7 bits)
        r->unstuff = d > 0x8f;
    }
    return (uint32_t)r->tmp;
}
static void ht_rev_advance(HtRev *r, int n) { r->tmp >>= n; r->bits -= n; }
static void ht_vlc_init(HtRev *r, const uint8_t *data, int lcup, int scup) {   // (starts in the middle of a byte)
    unsigned d = data[lcup - 2];
    *r = (HtRev){data + lcup - 3, scup - 2, d >> 4, 0, (d | 15) > 0x8f};
    r->bits = 4 - ((r->tmp & 7) == 7);
}

typedef struct { const uint8_t *p; int size; uint64_t tmp; int bits, unstuff, k; } HtMel;   // MSB first
static void ht_mel_fill(HtMel *m) {
    while (m->bits < 32) {
        unsigned d = m->size > 0 ? *m->p : 0xff;
        if (m->size == 1) d |= 15;   // (its last byte is shared with the VLC bits)
        if (m->size > 0) m->p++;
        m->size--;
        int nb = 8 - m->unstuff;
        m->tmp |= (uint64_t)d << (64 - m->bits - nb);
        m->bits += nb;
        m->unstuff = d == 0xff;
    }
}
// the next run of MEL events: (zeros << 1) | ended by a one
static int ht_mel_run(HtMel *m) {
    static const int EXP[13] = {0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 4, 5};
    ht_mel_fill(m);
    int e = EXP[m->k], run;
    if (m->tmp >> 63) {
        run = ((1 << e) - 1) << 1;
        m->k = m->k < 12 ? m->k + 1 : 12;
        m->tmp <<= 1; m->bits -= 1;
    } else {
        run = (int)(m->tmp >> (63 - e)) & ((1 << e) - 1);
        m->k = m->k > 0 ? m->k - 1 : 0;
        m->tmp <<= e + 1; m->bits -= e + 1;
        run = (run << 1) + 1;
    }
    return run;
}

// One sample of a quad from the MagSgn bits: sign in bit 31, the magnitude with its bin centre at plane p - 1.
static inline uint32_t ht_sample(HtFwd *ms, uint32_t inf, int bit, uint32_t U_q, int p, uint32_t *v_n) {
    *v_n = 0;
    if (!(inf & (1u << (4 + bit)))) return 0;
    uint32_t w = ht_fwd_fetch(ms);
    uint32_t m_n = U_q - ((inf >> (12 + bit)) & 1);
    ht_fwd_advance(ms, (int)m_n);
    uint32_t v = w & (uint32_t)((1ull << m_n) - 1);
    v |= ((inf >> (8 + bit)) & 1) << m_n;
    v |= 1;
    *v_n = v;
    return w << 31 | (v + 2) << (p - 1);
}

// ht_decode's scratch for a code-block of width x height, in uint16_t: *zeroed of them cleared before each use
// (the quads' and the magnitude exponents' rows), the whole is returned.
static size_t ht_scratch(int width, int height, size_t *zeroed) {
    int sstr = ((width + 2) + 7) & ~7, mstr = ((((width + 3) >> 2) + 2) + 7) & ~7;
    size_t need = (size_t)sstr * ((height + 1) / 2 + 2);
    if ((size_t)mstr * ((height + 3) / 4 + 2) > need) need = (size_t)mstr * ((height + 3) / 4 + 2);
    *zeroed = need;
    return need + (size_t)(width / 2 + 8) * 2 + (size_t)(width / 4 + 8);
}

// out: w x h samples (stride), sign and magnitude as above (bit 30: the band's top plane when zbp is 0
// and its Mb 31). data: the cleanup segment (lcup bytes), then the refinement one (len2). 0, or -1.
static int ht_decode(const uint8_t *data, int lcup, int len2, int passes, int zbp, uint32_t *out,
                     int width, int height, int stride, int causal, uint16_t *scratch, size_t scratch_n) {
    if (passes > 1 && !len2) passes = 1;
    if (passes > 3 || zbp > 29 || lcup < 2) return -1;
    if (zbp == 29) passes = 1;   // (the refinement passes would be below plane 0)
    int p = 30 - zbp;   // the cleanup's least significant plane
    int scup = (data[lcup - 1] << 4) + (data[lcup - 2] & 15);
    if (scup < 2 || scup > lcup || scup > 4079) return -1;
    int sstr = ((width + 2) + 7) & ~7, mstr = ((((width + 3) >> 2) + 2) + 7) & ~7;
    size_t need;
    if (ht_scratch(width, height, &need) > scratch_n) return -1;
    memset(scratch, 0, need * sizeof(uint16_t));
    uint32_t mmsbp2 = (uint32_t)zbp + 2;
    // 1. the quads' significance, EMB and U: MEL and VLC (from the end of the segment backwards)
    {
        HtMel mel = {data + lcup - scup, scup - 1, 0, 0, 0, 0};
        HtRev vlc;
        ht_vlc_init(&vlc, data, lcup, scup);
        int run = ht_mel_run(&mel);
        uint32_t c_q = 0, vlc_val;
        uint16_t *sp = scratch;
        for (int x = 0; x < width; sp += 4) {   // the first row of quads
            vlc_val = ht_rev_fetch(&vlc);
            uint16_t t0 = VLC0[c_q + (vlc_val & 0x7f)];
            if (c_q == 0) {
                run -= 2;
                t0 = run == -1 ? t0 : 0;
                if (run < 0) run = ht_mel_run(&mel);
            }
            sp[0] = t0;
            x += 2;
            c_q = ((t0 & 0x10u) << 3) | ((t0 & 0xe0u) << 2);
            ht_rev_advance(&vlc, t0 & 7);
            vlc_val = ht_rev_fetch(&vlc);
            uint16_t t1 = VLC0[c_q + (vlc_val & 0x7f)];
            if (c_q == 0 && x < width) {
                run -= 2;
                t1 = run == -1 ? t1 : 0;
                if (run < 0) run = ht_mel_run(&mel);
            }
            t1 = x < width ? t1 : 0;
            sp[2] = t1;
            x += 2;
            c_q = ((t1 & 0x10u) << 3) | ((t1 & 0xe0u) << 2);
            ht_rev_advance(&vlc, t1 & 7);
            vlc_val = ht_rev_fetch(&vlc);
            uint32_t uvlc_mode = ((t0 & 8u) << 3) | ((t1 & 8u) << 4);
            if (uvlc_mode == 0xc0) {
                run -= 2;
                uvlc_mode += run == -1 ? 0x40 : 0;
                if (run < 0) run = ht_mel_run(&mel);
            }
            uint32_t e = UVLC0[uvlc_mode + (vlc_val & 0x3f)];
            ht_rev_advance(&vlc, e & 7);
            vlc_val = ht_rev_fetch(&vlc);
            e >>= 3;
            uint32_t len = e & 15, tmp = vlc_val & ((1u << len) - 1);
            ht_rev_advance(&vlc, (int)len);
            e >>= 4;
            len = e & 7;
            e >>= 3;
            sp[1] = (uint16_t)(1 + (e & 7) + (tmp & ~(0xffu << len)));
            sp[3] = (uint16_t)(1 + (e >> 3) + (tmp >> len));
        }
        sp[0] = sp[1] = 0;
        for (int y = 2; y < height; y += 2) {   // the other rows: their context from the row above
            c_q = 0;
            sp = scratch + (size_t)(y >> 1) * sstr;
            for (int x = 0; x < width; sp += 4) {
                c_q |= (uint32_t)(sp[0 - sstr] & 0xa0u) << 2;
                c_q |= (uint32_t)(sp[2 - sstr] & 0x20u) << 4;
                vlc_val = ht_rev_fetch(&vlc);
                uint16_t t0 = VLC1[c_q + (vlc_val & 0x7f)];
                if (c_q == 0) {
                    run -= 2;
                    t0 = run == -1 ? t0 : 0;
                    if (run < 0) run = ht_mel_run(&mel);
                }
                sp[0] = t0;
                x += 2;
                c_q = ((t0 & 0x40u) << 2) | ((t0 & 0x80u) << 1);
                c_q |= sp[0 - sstr] & 0x80;
                c_q |= (uint32_t)(sp[2 - sstr] & 0xa0u) << 2;
                c_q |= (uint32_t)(sp[4 - sstr] & 0x20u) << 4;
                ht_rev_advance(&vlc, t0 & 7);
                vlc_val = ht_rev_fetch(&vlc);
                uint16_t t1 = VLC1[c_q + (vlc_val & 0x7f)];
                if (c_q == 0 && x < width) {
                    run -= 2;
                    t1 = run == -1 ? t1 : 0;
                    if (run < 0) run = ht_mel_run(&mel);
                }
                t1 = x < width ? t1 : 0;
                sp[2] = t1;
                x += 2;
                c_q = ((t1 & 0x40u) << 2) | ((t1 & 0x80u) << 1);
                c_q |= sp[2 - sstr] & 0x80;
                ht_rev_advance(&vlc, t1 & 7);
                vlc_val = ht_rev_fetch(&vlc);
                uint32_t uvlc_mode = ((t0 & 8u) << 3) | ((t1 & 8u) << 4);
                uint32_t e = UVLC1[uvlc_mode + (vlc_val & 0x3f)];
                ht_rev_advance(&vlc, e & 7);
                vlc_val = ht_rev_fetch(&vlc);
                e >>= 3;
                uint32_t len = e & 15, tmp = vlc_val & ((1u << len) - 1);
                ht_rev_advance(&vlc, (int)len);
                e >>= 4;
                len = e & 7;
                e >>= 3;
                sp[1] = (uint16_t)((e & 7) + (tmp & ~(0xffu << len)));
                sp[3] = (uint16_t)((e >> 3) + (tmp >> len));
            }
            sp[0] = sp[1] = 0;
        }
    }
    // 2. the samples: MagSgn (forward from the start)
    {
        uint32_t *v_n_buf = (uint32_t *)(void *)(scratch + need);   // (width / 2 + 8 of them)
        memset(v_n_buf, 0, (size_t)(width / 2 + 8) * sizeof(uint32_t));
        HtFwd ms;
        ht_fwd_init(&ms, data, lcup - scup, 0xff);
        for (int y = 0; y < height; y += 2) {
            uint16_t *sp = scratch + (size_t)(y >> 1) * sstr;
            uint32_t *vp = v_n_buf, *dp = out + (size_t)y * stride, prev_v_n = 0;
            for (int x = 0; x < width; sp += 2, ++vp) {
                uint32_t inf = sp[0], U_q;
                if (y == 0) U_q = sp[1];
                else {
                    uint32_t gamma = inf & 0xf0; gamma &= gamma - 0x10;   // (more than one sample significant)
                    uint32_t emax = vp[0] | vp[1];
                    emax = 31 - (uint32_t)__builtin_clz(emax | 2);
                    U_q = sp[1] + (gamma ? emax : 1);
                }
                if (U_q > mmsbp2) return -1;
                uint32_t v0, v1;
                dp[0] = ht_sample(&ms, inf, 0, U_q, p, &v0);
                dp[stride] = ht_sample(&ms, inf, 1, U_q, p, &v1);
                vp[0] = prev_v_n | v1;
                prev_v_n = 0;
                ++dp;
                if (++x >= width) { ++vp; break; }
                dp[0] = ht_sample(&ms, inf, 2, U_q, p, &v0);
                dp[stride] = ht_sample(&ms, inf, 3, U_q, p, &v1);
                prev_v_n = v1;
                ++dp;
                ++x;
            }
            vp[0] = prev_v_n;
        }
    }
    if (passes == 1) return 0;
    // 3. significance propagation: sigma, 4 x 4 samples in 16 bits (a column a nibble)
    uint16_t *sigma = scratch;
    {
        int y;
        for (y = 0; y < height; y += 4) {
            uint16_t *sp = scratch + (size_t)(y >> 1) * sstr, *dp = sigma + (size_t)(y >> 2) * mstr;
            for (int x = 0; x < width; x += 4, sp += 4, ++dp) {
                uint32_t t0 = ((sp[0] & 0x30u) >> 4) | ((sp[0] & 0xc0u) >> 2);
                t0 |= ((sp[2] & 0x30u) << 4) | ((sp[2] & 0xc0u) << 6);
                uint32_t t1 = ((sp[0 + sstr] & 0x30u) >> 2) | (sp[0 + sstr] & 0xc0u);
                t1 |= ((sp[2 + sstr] & 0x30u) << 6) | ((sp[2 + sstr] & 0xc0u) << 8);
                // (a quad's second column past the width: never significant in a valid stream, and nothing is
                // written there; damaged data could still mark it, and steps 3 / 4 would write past the row)
                if (width - x < 4) t0 &= (1u << (width - x) * 4) - 1, t1 &= (1u << (width - x) * 4) - 1;
                dp[0] = (uint16_t)(t0 | t1);
            }
            dp[0] = 0;
        }
        uint16_t *dp = sigma + (size_t)(y >> 2) * mstr;
        for (int x = 0; x < width; x += 4, ++dp) dp[0] = 0;
        dp[0] = 0;
    }
    {
        uint16_t *prev_row_sig = scratch + need + (size_t)(width / 2 + 8) * 2;   // (width / 4 + 8)
        memset(prev_row_sig, 0, (size_t)(width / 4 + 8) * sizeof(uint16_t));
        HtFwd sigprop;
        ht_fwd_init(&sigprop, data + lcup, len2, 0);
        for (int y = 0; y < height; y += 4) {
            uint32_t pattern = 0xffffu;
            if (height - y < 4) pattern = height - y < 2 ? 0x1111u : height - y < 3 ? 0x3333u : 0x7777u;
            uint32_t prev = 0;
            uint16_t *prev_sig = prev_row_sig, *cur_sig = sigma + (size_t)(y >> 2) * mstr;
            uint32_t *dpp = out + (size_t)y * stride;
            for (int x = 0; x < width; x += 4, ++cur_sig, ++prev_sig) {
                int s = x + 4 - width;
                if (s > 0) pattern >>= s * 4;
                uint32_t ps = prev_sig[0] | (uint32_t)prev_sig[1] << 16;
                uint32_t ns = cur_sig[mstr] | (uint32_t)cur_sig[mstr + 1] << 16;
                uint32_t u = (ps & 0x88888888u) >> 3;
                if (!causal) u |= (ns & 0x11111111u) << 3;
                uint32_t cs = cur_sig[0] | (uint32_t)cur_sig[1] << 16;
                uint32_t mbr = cs;
                mbr |= (cs & 0x77777777u) << 1;
                mbr |= (cs & 0xeeeeeeeeu) >> 1;
                mbr |= u;
                uint32_t t = mbr;
                mbr |= t << 4;
                mbr |= t >> 4;
                mbr |= prev >> 12;
                mbr &= pattern;
                mbr &= ~cs;
                uint32_t new_sig = mbr;
                if (new_sig) {
                    uint32_t cwd = ht_fwd_fetch(&sigprop), cnt = 0, col_mask = 0xf, inv_sig = ~cs & pattern;
                    static const uint32_t SPREAD[4] = {0x33u, 0x76u, 0xecu, 0xc8u};
                    for (int i = 0; i < 16; i += 4, col_mask <<= 4) {
                        if (!(col_mask & new_sig)) continue;
                        uint32_t sample_mask = 0x1111u & col_mask;
                        for (int k = 0; k < 4; k++, sample_mask <<= 1) {
                            if (!(new_sig & sample_mask)) continue;
                            new_sig &= ~sample_mask;
                            if (cwd & 1) new_sig |= (SPREAD[k] << i) & inv_sig;
                            cwd >>= 1; ++cnt;
                        }
                    }
                    if (new_sig) {
                        uint32_t *dp = dpp + x, val = 3u << (p - 2);
                        col_mask = 0xf;
                        for (int i = 0; i < 4; ++i, ++dp, col_mask <<= 4) {
                            if (!(col_mask & new_sig)) continue;
                            uint32_t sample_mask = 0x1111u & col_mask;
                            for (int k = 0; k < 4; k++, sample_mask += sample_mask)
                                if (new_sig & sample_mask) { dp[(size_t)k * stride] = cwd << 31 | val; cwd >>= 1; ++cnt; }
                        }
                    }
                    ht_fwd_advance(&sigprop, (int)cnt);
                }
                new_sig |= cs;
                *prev_sig = (uint16_t)new_sig;
                t = new_sig;
                new_sig |= (t & 0x7777) << 1;
                new_sig |= (t & 0xeeee) >> 1;
                prev = (new_sig | u) & 0xf000;
            }
        }
    }
    if (passes == 2) return 0;
    // 4. magnitude refinement (backwards from the end of the refinement segment)
    {
        HtRev mrp = {data + lcup + len2 - 1, len2, 0, 0, 1};
        uint32_t half = 1u << (p - 2);
        for (int y = 0; y < height; y += 4) {
            uint16_t *cur_sig = sigma + (size_t)(y >> 2) * mstr;
            uint32_t *dpp = out + (size_t)y * stride;
            for (int i = 0; i < width; i += 8, cur_sig += 2) {
                uint32_t cwd = ht_rev_fetch(&mrp);
                uint32_t sig = cur_sig[0] | (uint32_t)cur_sig[1] << 16, col_mask = 0xf;
                if (sig) for (int j = 0; j < 8; ++j, col_mask <<= 4) {
                    if (!(sig & col_mask)) continue;
                    uint32_t *dp = dpp + i + j, sample_mask = 0x11111111u & col_mask;
                    for (int k = 0; k < 4; ++k, sample_mask += sample_mask, dp += stride) {
                        if (!(sig & sample_mask)) continue;
                        uint32_t sym = ((1 - (cwd & 1)) << (p - 1)) | half;
                        dp[0] ^= sym;
                        cwd >>= 1;
                    }
                }
                ht_rev_advance(&mrp, __builtin_popcount(sig));
            }
        }
    }
    return 0;
}

// A code-block's coefficient into dst at `at`: mag twice its magnitude (the bin centre in), neg its sign; the ROI's
// shift undone, then as an integer (reversible) or scaled by the band's step.
static inline __attribute__((always_inline)) void put_coefficient(void *dst, size_t at, const Coding *co, const Band *b,
                                                                  uint32_t mag, int neg) {
    if (co->roi && (mag >> 1) >= (1u << co->roi)) mag >>= co->roi;
    if (co->reversible) ((int32_t *)dst)[at] = neg ? -(int32_t)(mag >> 1) : (int32_t)(mag >> 1);
    else { float f = (float)(mag * 0.5 * b->step); ((float *)dst)[at] = neg ? -f : f; }
}

// An HT code-block: its cleanup segment and its refinement segment (both passes in one) decoded,
// then the samples written as block_decode's are.
static int ht_block(Jpx *j, const Block *cb, const Band *b, const Coding *co, void *dst, int stride, int ox, int oy) {
    const Segment *s1 = cb->first, *s2 = s1 ? s1->next : NULL;
    if (!s1 || s1->first || s1->passes != 1 || (s2 && s2->next) || s1->len < 2 || s1->len > 65535 || (s2 && s2->len > 2047)) return 1;
    int w = cb->x1 - cb->x0, h = cb->y1 - cb->y0, len1 = (int)s1->len, len2 = s2 ? (int)s2->len : 0;
    int passes = 1 + (s2 ? s2->passes : 0);
    size_t zeroed, nscratch = ht_scratch(w, h, &zeroed), rows = (size_t)((h + 3) & ~3);
    uint8_t *data = jalloc(j, (size_t)len1 + len2 + 8);
    uint32_t *out = jalloc(j, (size_t)w * rows * sizeof(uint32_t));
    uint16_t *scratch = jalloc(j, nscratch * sizeof(uint16_t));
    int rc = -1;
    if (data && out && scratch) {
        memcpy(data, s1->data, (size_t)len1);
        if (len2) memcpy(data + len1, s2->data, (size_t)len2);
        rc = ht_decode(data, len1, len2, passes, cb->zbp, out, w, h, w, co->style & 8, scratch, nscratch) ? 1 : 0;
    }
    if (!rc) for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        uint32_t v = out[(size_t)y * w + x];
        put_coefficient(dst, (size_t)(oy + y) * stride + ox + x, co, b, (v & 0x7fffffff) >> (30 - b->mb), (int)(v >> 31));
    }
    jfree(j, data); jfree(j, out); jfree(j, scratch);
    return rc;
}

static int block_decode(Jpx *j, const Block *cb, const Band *b, const Coding *co, void *dst, int stride, int ox, int oy) {
    if (!cb->passes) return 0;
    if (co->style & 64) return ht_block(j, cb, b, co, dst, stride, ox, oy);
    Coeff c = {0}; c.w = cb->x1 - cb->x0; c.h = cb->y1 - cb->y0; c.stride = c.w + 2;
    c.causal = co->style & 8;
    c.zc = zc_lut[b->orient == 3 ? 2 : b->orient == 1 ? 1 : 0];
    size_t count = (size_t)c.stride * (c.h + 2);
    c.state = jalloc(j, count * sizeof(uint16_t)); c.mag = jalloc(j, count * sizeof(uint32_t));
    if (!c.state || !c.mag) { jfree(j, c.state); jfree(j, c.mag); return -1; }
    contexts(c.cx);
    int rc = 1;   // (damaged data: the bit-planes decoded so far are kept)
    for (const Segment *s = cb->first; s; s = s->next) {
        c.raw = (co->style & 1) && s->first >= 10 && s->first % 3 != 0;
        if (c.raw) c.rb = (Bits){s->data, s->data ? s->data + s->len : NULL, 0, 0, 0};
        else mq_init(&c.mq, s->data, s->len);
        for (int pass = s->first; pass < s->first + s->passes; pass++) {
            int type = pass % 3;   // 0 cleanup, 1 significance propagation, 2 refinement
            int bp = b->mb - cb->zbp - 1 - (pass + 2) / 3;
            if (bp < 0 || bp > 29) goto write;
            for (int y0 = 0; y0 < c.h; y0 += 4) for (int x = 0; x < c.w; x++) {
                int start = y0, stop = imin(y0 + 4, c.h), run = type == 0 && stop == y0 + 4;
                if (run) for (int y = start; y < stop; y++) {
                    int k = (y + 1) * c.stride + x + 1;
                    if ((c.state[k] & (SIG | VISIT)) || neighbours(&c, k, y)) { run = 0; break; }
                }
                if (run) {
                    if (!mq_bit(&c.mq, c.cx + 17)) continue;
                    int skip = mq_bit(&c.mq, c.cx + 18) << 1; skip |= mq_bit(&c.mq, c.cx + 18);
                    start += skip; significant(&c, x, start++, bp);
                }
                for (int y = start; y < stop; y++) {
                    int k = (y + 1) * c.stride + x + 1;
                    uint16_t state = c.state[k];
                    if (type == 2) {
                        if (!(state & SIG) || (state & VISIT)) continue;
                        int cx = state & REFINE ? 16 : neighbours(&c, k, y) ? 15 : 14;
                        unsigned bit = (unsigned)decision(&c, cx);
                        c.mag[k] = (c.mag[k] & ~(1u << (bp + 1))) | (bit << (bp + 1)) | (1u << bp);
                        c.state[k] |= REFINE;
                    } else {
                        if (state & (SIG | VISIT)) continue;
                        int cx = zcontext(&c, x, y);
                        if (type == 1 && !cx) continue;
                        if (decision(&c, cx)) significant(&c, x, y, bp);
                        if (type == 1) c.state[k] |= VISIT;
                    }
                }
            }
            if (type == 0) {
                for (size_t i = 0; i < count; i++) c.state[i] &= (uint16_t)~VISIT;
                if (co->style & 32) {
                    unsigned v = 0; for (int i = 0; i < 4; i++) v = (v << 1) | mq_bit(&c.mq, c.cx + 18);
                    if (v != 10) goto write;
                }
            }
            if (c.raw && c.rb.error) goto write;
            if (co->style & 2) contexts(c.cx);
        }
    }
    rc = 0;
write:
    for (int y = 0; y < c.h; y++) for (int x = 0; x < c.w; x++) {
        int k = (y + 1) * c.stride + x + 1;
        put_coefficient(dst, (size_t)(oy + y) * stride + ox + x, co, b, c.mag[k], c.state[k] & NEG);
    }
    jfree(j, c.state); jfree(j, c.mag); return rc;
}

// --- inverse wavelets and component transforms (annexes E, F, G) ------------------------------
// The coefficients: int32 for the reversible 5/3 wavelet (exact: at most 30 magnitude bit-planes,
// the lifting sums in 64 bits), float for the irreversible 9/7 (its output is 16 bits at most).
// Half the memory traffic of doubles: the wavelets and the output are bound by it.
// v is in spatial parity order, not packed low/high order. Reflection duplicates the single
// available neighbour at an edge.
static void inverse_line_i(int32_t *v, int n, int origin) {
    if (n == 1) { if (origin & 1) v[0] /= 2; return; }   // (exact: a lone high-pass sample is even)
    int even = origin & 1, odd = 1 - even;
    for (int i = even; i < n; i += 2) {
        int64_t a = v[i ? i - 1 : i + 1], b = v[i + 1 < n ? i + 1 : i - 1];
        v[i] = (int32_t)(v[i] - ((a + b + 2) >> 2));   // (64 bits: a damaged image wraps, not overflows)
    }
    for (int i = odd; i < n; i += 2) {
        int64_t a = v[i ? i - 1 : i + 1], b = v[i + 1 < n ? i + 1 : i - 1];
        v[i] = (int32_t)(v[i] + ((a + b) >> 1));
    }
}
static const float K97 = 1.230174104914001f;
static const float C97[4] = {-0.443506852043971f, -0.882911075530934f, 0.052980118572961f, 1.586134342059924f};
static void inverse_line_f(float *v, int n, int origin) {
    if (n == 1) { if (origin & 1) v[0] *= 0.5f; return; }
    int even = origin & 1, odd = 1 - even;
    for (int i = 0; i < n; i++) v[i] *= ((i + origin) & 1) ? 1 / K97 : K97;
    for (int s = 0; s < 4; s++) {
        float k = C97[s];
        int i = (s & 1) ? odd : even;
        if (i == 0) { v[0] += k * 2 * v[1]; i = 2; }   // (the edges reflected, the inside without checks)
        for (; i + 1 < n; i += 2) v[i] += k * (v[i - 1] + v[i + 1]);
        if (i < n) v[i] += k * 2 * v[i - 1];
    }
}
// Work on a narrow strip of adjacent columns in row order. Gathering/scattering a whole
// column touches one cache line per sample; strips reuse the lines and let the lifting
// steps operate on consecutive samples (SIMD on the host), with the same rounding order.
#define COLUMN_BATCH 16
static void inverse_columns_i(int32_t *plane, int stride, int w, int h, int origin, int low, int32_t *tmp) {
    int batch = imin(w, COLUMN_BATCH), even = origin & 1, odd = 1 - even;
    for (int x0 = 0; x0 < w; x0 += batch) {
        int cols = imin(batch, w - x0), lo = 0, hi = low;
        for (int y = 0; y < h; y++) {
            int sy = ((y + origin) & 1) ? hi++ : lo++;
            memcpy(tmp + (size_t)y * batch, plane + (size_t)sy * stride + x0, (size_t)cols * sizeof(int32_t));
        }
        if (h == 1) {
            if (origin & 1) for (int x = 0; x < cols; x++) tmp[x] /= 2;
        } else {
            for (int y = even; y < h; y += 2) {
                int32_t *v = tmp + (size_t)y * batch;
                const int32_t *a = tmp + (size_t)(y ? y - 1 : y + 1) * batch, *b = tmp + (size_t)(y + 1 < h ? y + 1 : y - 1) * batch;
                for (int x = 0; x < cols; x++) v[x] = (int32_t)(v[x] - (((int64_t)a[x] + b[x] + 2) >> 2));
            }
            for (int y = odd; y < h; y += 2) {
                int32_t *v = tmp + (size_t)y * batch;
                const int32_t *a = tmp + (size_t)(y ? y - 1 : y + 1) * batch, *b = tmp + (size_t)(y + 1 < h ? y + 1 : y - 1) * batch;
                for (int x = 0; x < cols; x++) v[x] = (int32_t)(v[x] + (((int64_t)a[x] + b[x]) >> 1));
            }
        }
        for (int y = 0; y < h; y++) memcpy(plane + (size_t)y * stride + x0, tmp + (size_t)y * batch, (size_t)cols * sizeof(int32_t));
    }
}
static void inverse_columns_f(float *plane, int stride, int w, int h, int origin, int low, float *tmp) {
    int batch = imin(w, COLUMN_BATCH), even = origin & 1, odd = 1 - even;
    for (int x0 = 0; x0 < w; x0 += batch) {
        int cols = imin(batch, w - x0), lo = 0, hi = low;
        for (int y = 0; y < h; y++) {
            int sy = ((y + origin) & 1) ? hi++ : lo++;
            memcpy(tmp + (size_t)y * batch, plane + (size_t)sy * stride + x0, (size_t)cols * sizeof(float));
        }
        if (h == 1) {
            if (origin & 1) for (int x = 0; x < cols; x++) tmp[x] *= 0.5f;
        } else {
            for (int y = 0; y < h; y++) {
                float scale = ((y + origin) & 1) ? 1 / K97 : K97;
                for (int x = 0; x < cols; x++) tmp[(size_t)y * batch + x] *= scale;
            }
            for (int s = 0; s < 4; s++) for (int y = (s & 1) ? odd : even; y < h; y += 2) {
                float *v = tmp + (size_t)y * batch, k = C97[s];
                const float *a = tmp + (size_t)(y ? y - 1 : y + 1) * batch, *b = tmp + (size_t)(y + 1 < h ? y + 1 : y - 1) * batch;
                for (int x = 0; x < cols; x++) v[x] += k * (a[x] + b[x]);
            }
        }
        for (int y = 0; y < h; y++) memcpy(plane + (size_t)y * stride + x0, tmp + (size_t)y * batch, (size_t)cols * sizeof(float));
    }
}
typedef struct {
    const Block *cb; const Band *band; const Coding *coding;
    void *plane; int stride, x, y;
} BlockJob;

// A component's inverse wavelets, level by level: its rows, then its columns (F.3). With parallel,
// the rows in groups and the columns in groups of strips at once, each group with its own buffer
// (the rows of a level are independent, so are the strips of columns).
static int component_wavelet(Jpx *j, Component *tc, const Coding *co, int parallel) {
    int stride = tc->stride, height = cshift(tc->y1, j->reduce) - cshift(tc->y0, j->reduce);
    if (!stride || !height || co->nl <= j->reduce) return 0;
    int error = 0, *err = &error;
    for (int r = 1; r <= co->nl - j->reduce && !error; r++) {
        Resolution *rs = tc->res + r;
        int lw = cshift(tc->x1, co->nl - r + 1) - cshift(tc->x0, co->nl - r + 1);
        int lh = cshift(tc->y1, co->nl - r + 1) - cshift(tc->y0, co->nl - r + 1);
        int w = rs->x1 - rs->x0, h = rs->y1 - rs->y0, rx0 = rs->x0, ry0 = rs->y0, rev = co->reversible;
        if (!w || !h) continue;   // (a tile's edge can leave a level no columns or no rows: nothing to lift)
        void *plane = tc->plane;
        // (groups: enough of them to keep the workers busy, not so many that their buffers cost)
        int rowGroups = parallel && (size_t)w * h >= (32u << 10) ? imin(h, 64) : 1;
        nitro_body rows = ^(size_t g) {
            int y0 = part(h, g, rowGroups), y1 = part(h, g + 1, rowGroups);
            void *line = jalloc(j, (size_t)w * 4);
            if (!line) { __atomic_store_n(err, 1, __ATOMIC_RELAXED); return; }
            // (a row: its low half to the even places, its high half to the odd ones, then lifted)
            int first = rx0 & 1, nlow = (w + 1 - first) / 2;
            for (int y = y0; y < y1; y++) {
                if (rev) {
                    int32_t *row = (int32_t *)plane + (size_t)y * stride, *l = line;
                    for (int i = 0; i < nlow; i++) l[first + 2 * i] = row[i];
                    for (int i = 0; i < w - nlow; i++) l[1 - first + 2 * i] = row[lw + i];
                    inverse_line_i(l, w, rx0);
                    memcpy(row, l, (size_t)w * 4);
                } else {
                    float *row = (float *)plane + (size_t)y * stride, *l = line;
                    for (int i = 0; i < nlow; i++) l[first + 2 * i] = row[i];
                    for (int i = 0; i < w - nlow; i++) l[1 - first + 2 * i] = row[lw + i];
                    inverse_line_f(l, w, rx0);
                    memcpy(row, l, (size_t)w * 4);
                }
            }
            jfree(j, line);
        };
        nitro_parallel((size_t)rowGroups, rows);
        if (error) break;
        int strips = cdiv(w, COLUMN_BATCH), colGroups = parallel && (size_t)w * h >= (32u << 10) ? imin(strips, 16) : 1;   // (each its column buffer: within the memory limit)
        nitro_body cols = ^(size_t g) {
            int s0 = part(strips, g, colGroups), s1 = part(strips, g + 1, colGroups);
            int x0 = s0 * COLUMN_BATCH, x1 = imin(w, s1 * COLUMN_BATCH);
            if (x1 <= x0) return;
            void *tmp = jalloc(j, (size_t)h * COLUMN_BATCH * 4);
            if (!tmp) { __atomic_store_n(err, 1, __ATOMIC_RELAXED); return; }
            if (rev) inverse_columns_i((int32_t *)plane + x0, stride, x1 - x0, h, ry0, lh, tmp);
            else inverse_columns_f((float *)plane + x0, stride, x1 - x0, h, ry0, lh, tmp);
            jfree(j, tmp);
        };
        nitro_parallel((size_t)colGroups, cols);
    }
    return error ? -1 : 0;
}

// A sample moved up by its bias (as v), as a 16-bit output value 0 .. max.
static inline __attribute__((always_inline)) uint16_t out_i(int64_t v, int64_t max) { return (uint16_t)(v <= 0 ? 0 : v >= max ? max : v); }
static inline __attribute__((always_inline)) uint16_t out_f(float v, float max) {
    return (uint16_t)(v <= 0 ? 0 : v >= max ? max : floorf(v + 0.5f));
}

// The inverse component transforms (G.2, G.3): the three components' values at a place to R G B, in place.
static inline __attribute__((always_inline)) void rct_inverse(int64_t *a, int64_t *b, int64_t *c) {
    int64_t y = *a, u = *b, v = *c, g = y - ((u + v) >> 2);
    *a = v + g; *b = g; *c = u + g;
}
static inline __attribute__((always_inline)) void ict_inverse(float *a, float *b, float *c) {
    float y = *a, u = *b, v = *c;
    *a = y + 1.402f * v; *b = y - 0.34413f * u - 0.71414f * v; *c = y + 1.772f * u;
}

static int tile_decode(Jpx *j, Tile *t) {
    size_t count = 0, samples = 0;
    for (int c = 0; c < j->nc; c++) {
        Component *tc = t->comp + c;
        if (t->coding[c].nl < j->reduce) return -1;
        // Only the retained resolutions occupy the coefficient plane. Full-grid tile
        // coordinates still describe packet/sub-band geometry, not this allocation.
        const Resolution *rs = tc->res + t->coding[c].nl - j->reduce;
        tc->stride = rs->x1 - rs->x0;
        size_t n = (size_t)tc->stride * (rs->y1 - rs->y0);
        if (n && !(tc->plane = jalloc(j, n * 4))) return -1;
        samples += n;
        for (int r = 0; r <= t->coding[c].nl - j->reduce; r++) {
            Resolution *rs = tc->res + r;
            for (int p = 0; p < rs->nx * rs->ny; p++) for (int b = 0; b < (r ? 3 : 1); b++) {
                Band *band = rs->prec[p].band + b;
                for (int i = 0; i < band->nx * band->ny; i++) if (band->cb[i].passes) count++;
            }
        }
    }
    BlockJob *jobs = jalloc(j, count * sizeof(BlockJob));
    if (!jobs) return -1;
    size_t at = 0;
    for (int c = 0; c < j->nc; c++) {
        Component *tc = t->comp + c; const Coding *co = t->coding + c;
        int stride = tc->stride;
        for (int r = 0; r <= co->nl - j->reduce; r++) {
            Resolution *rs = tc->res + r;
            int lw = r ? cshift(tc->x1, co->nl - r + 1) - cshift(tc->x0, co->nl - r + 1) : 0;
            int lh = r ? cshift(tc->y1, co->nl - r + 1) - cshift(tc->y0, co->nl - r + 1) : 0;
            for (int p = 0; p < rs->nx * rs->ny; p++) for (int b = 0; b < (r ? 3 : 1); b++) {
                Band *band = rs->prec[p].band + b;
                int n = co->nl - r + (r != 0), bx = band->orient & 1, by = band->orient >> 1;
                int x0 = cshift(tc->x0 - (bx ? 1 << (n - 1) : 0), n);
                int y0 = cshift(tc->y0 - (by ? 1 << (n - 1) : 0), n);
                for (int i = 0; i < band->nx * band->ny; i++) {
                    Block *cb = band->cb + i;
                    if (cb->passes) jobs[at++] = (BlockJob){cb, band, co, tc->plane, stride,
                                                          cb->x0 - x0 + bx * lw, cb->y0 - y0 + by * lh};
                }
            }
        }
    }
    // Packed sub-bands occupy disjoint rectangles, including those of different resolutions.
    // Decode every code-block before combining resolutions; workers never share coefficient state.
    int error = 0, *err = &error;
    int parallel = !j->serial && samples >= (64u << 10) && count >= 16;
    nitro_body decode = ^(size_t i) {
        const BlockJob *job = jobs + i;
        if (__atomic_load_n(err, __ATOMIC_RELAXED)) return;
        int rc = block_decode(j, job->cb, job->band, job->coding, job->plane, job->stride, job->x, job->y);
        if (rc < 0) __atomic_store_n(err, 1, __ATOMIC_RELAXED);
        else if (rc) __atomic_store_n(&j->damaged, 1, __ATOMIC_RELAXED);
    };
    if (parallel) nitro_parallel(count, decode);
    else for (size_t i = 0; i < count; i++) decode(i);
    jfree(j, jobs);
    if (error) return -1;
    // (the components one after the other, each in parallel inside: three of them kept three workers busy)
    for (int c = 0; c < j->nc; c++)
        if (component_wavelet(j, t->comp + c, t->coding + c, !j->serial)) return -1;
    // (the samples: the resolution reduce levels below the finest, the plane's top left corner)
    // Three components alike (no sub-sampling, one wavelet, one precision; an RGB or YCC photo): the
    // component transform and the output in one pass, a pixel's three samples written together
    const Resolution *r0 = t->comp[0].res + t->coding[0].nl - j->reduce;
    int fused = j->nc == 3;
    for (int c = 0; c < 3 && fused; c++) {
        const Resolution *rc = t->comp[c].res + t->coding[c].nl - j->reduce;
        fused = j->dx[c] == 1 && j->dy[c] == 1 && j->prec[c] == j->prec[0] && t->coding[c].reversible == t->coding[0].reversible &&
                rc->x0 == r0->x0 && rc->y0 == r0->y0 && rc->x1 == r0->x1 && rc->y1 == r0->y1 && t->comp[c].stride == t->comp[0].stride;
    }
    if (fused) {
        int stride = t->comp[0].stride, rh = r0->y1 - r0->y0, rev = t->coding[0].reversible, mct = t->mct;
        int w = j->oxs - j->ox0, oh = j->oys - j->oy0;
        int sx0 = imax(r0->x0, j->ox0), sx1 = imin(r0->x1, j->ox0 + w);
        void *pa = t->comp[0].plane, *pb = t->comp[1].plane, *pc = t->comp[2].plane;
        if (!pa || !pb || !pc) return 0;   // (a tile with no samples of this resolution)
        uint16_t *output = j->output;
        int64_t ib = (int64_t)1 << (j->prec[0] - 1), im = ((int64_t)1 << j->prec[0]) - 1;
        float fb = (float)ib, fm = (float)im;
        int groups = parallel ? imin(rh, 64) : 1;
        nitro_body pass = ^(size_t g) {
            for (int y = part(rh, g, groups), y1 = part(rh, g + 1, groups); y < y1; y++) {
                int oy = r0->y0 + y - j->oy0;
                if (oy < 0 || oy >= oh) continue;
                size_t row = (size_t)y * stride;   // (x - r0->x0 in it, x - j->ox0 on the output)
                uint16_t *o = output + (size_t)oy * w * 3;
                int ax = r0->x0, ox = j->ox0;
                if (rev) {
                    const int32_t *a = (const int32_t *)pa + row, *b = (const int32_t *)pb + row, *c = (const int32_t *)pc + row;
                    for (int x = sx0; x < sx1; x++) {
                        int64_t r = a[x - ax], gg = b[x - ax], bb = c[x - ax];
                        if (mct) rct_inverse(&r, &gg, &bb);
                        r += ib, gg += ib, bb += ib;
                        uint16_t *q = o + 3 * (size_t)(x - ox);
                        q[0] = out_i(r, im), q[1] = out_i(gg, im), q[2] = out_i(bb, im);
                    }
                } else {
                    const float *a = (const float *)pa + row, *b = (const float *)pb + row, *c = (const float *)pc + row;
                    for (int x = sx0; x < sx1; x++) {
                        float r = a[x - ax], gg = b[x - ax], bb = c[x - ax];
                        if (mct) ict_inverse(&r, &gg, &bb);
                        r += fb, gg += fb, bb += fb;
                        if (r != r || gg != gg || bb != bb) { __atomic_store_n(err, 1, __ATOMIC_RELAXED); return; }   // (NaN: damaged)
                        uint16_t *q = o + 3 * (size_t)(x - ox);
                        q[0] = out_f(r, fm), q[1] = out_f(gg, fm), q[2] = out_f(bb, fm);
                    }
                }
            }
        };
        nitro_parallel((size_t)groups, pass);
        return error ? -1 : 0;
    }
    // The component transform and the output, row by row (in groups at once with parallel: on one
    // worker they took as long as the wavelets on all)
    if (t->mct && t->comp[0].plane && t->comp[1].plane && t->comp[2].plane) {
        const Resolution *rs = t->comp[0].res + t->coding[0].nl - j->reduce;
        int stride = t->comp[0].stride, rw = rs->x1 - rs->x0, rh = rs->y1 - rs->y0, rev = t->coding[0].reversible;
        void *pa = t->comp[0].plane, *pb = t->comp[1].plane, *pc = t->comp[2].plane;
        int groups = parallel ? imin(rh, 64) : 1;
        nitro_body mct = ^(size_t g) {
            for (int y = part(rh, g, groups), y1 = part(rh, g + 1, groups); y < y1; y++) {
                size_t o = (size_t)y * stride;
                if (rev) {
                    int32_t *a = (int32_t *)pa + o, *b = (int32_t *)pb + o, *c = (int32_t *)pc + o;
                    for (int i = 0; i < rw; i++) {
                        int64_t r = a[i], g = b[i], bl = c[i];
                        rct_inverse(&r, &g, &bl);
                        a[i] = (int32_t)r; b[i] = (int32_t)g; c[i] = (int32_t)bl;
                    }
                } else {
                    float *a = (float *)pa + o, *b = (float *)pb + o, *c = (float *)pc + o;
                    for (int i = 0; i < rw; i++) ict_inverse(a + i, b + i, c + i);
                }
            }
        };
        nitro_parallel((size_t)groups, mct);
    }
    int w = j->oxs - j->ox0, oh = j->oys - j->oy0, nc = j->nc;
    uint16_t *output = j->output;
    for (int c = 0; c < nc; c++) {
        Component *tc = t->comp + c;
        const Resolution *rs = tc->res + t->coding[c].nl - j->reduce;
        int stride = tc->stride, rh = rs->y1 - rs->y0, dx = j->dx[c], dy = j->dy[c];
        // Both signed and unsigned samples are exposed with an unsigned bias to the caller.
        double bias = (double)((unsigned)1 << (j->prec[c] - 1)), max = ((unsigned)1 << j->prec[c]) - 1;
        // (the samples whose x is on the output: reduced, a sub-sampled component's edge may not be)
        int sx0 = rs->x0, sx1 = rs->x1;
        while (sx0 < sx1 && sx0 * dx - j->ox0 < 0) sx0++;
        while (sx1 > sx0 && (sx1 - 1) * dx - j->ox0 >= w) sx1--;
        const void *plane = tc->plane;
        if (!plane) continue;
        int rev = t->coding[c].reversible;
        int groups = parallel ? imin(rh, 64) : 1;
        nitro_body out = ^(size_t g) {
            for (int sy = rs->y0 + part(rh, g, groups), sy1 = rs->y0 + part(rh, g + 1, groups); sy < sy1; sy++) {
                int y = sy * dy - j->oy0;
                if (y < 0 || y >= oh) continue;
                size_t row = (size_t)(sy - rs->y0) * stride;   // (sx - rs->x0 in it)
                int ax = rs->x0;
                uint16_t *o = output + (size_t)y * w * nc + c;
                if (rev) {
                    const int32_t *s = (const int32_t *)plane + row;
                    int64_t ib = (int64_t)bias, im = (int64_t)max;
                    for (int sx = sx0; sx < sx1; sx++) {
                        int64_t v = (int64_t)s[sx - ax] + ib;
                        o[(size_t)(sx * dx - j->ox0) * nc] = out_i(v, im);
                    }
                } else {
                    const float *s = (const float *)plane + row;
                    float fb = (float)bias, fm = (float)max;
                    for (int sx = sx0; sx < sx1; sx++) {
                        float v = s[sx - ax] + fb;
                        if (v != v) { __atomic_store_n(err, 1, __ATOMIC_RELAXED); return; }   // (NaN: a damaged image)
                        o[(size_t)(sx * dx - j->ox0) * nc] = out_f(v, fm);
                    }
                }
            }
        };
        nitro_parallel((size_t)groups, out);
        if (error) return -1;
    }
    return 0;
}

static void tile_free(Jpx *j, Tile *t) {
    for (int c = 0; c < j->nc; c++) {
        for (int r = 0; r < LEVELS; r++) {
            Resolution *rs = &t->comp[c].res[r];
            if (!rs->prec) continue;
            for (int p = 0; p < rs->nx * rs->ny; p++) for (int b = 0; b < (r ? 3 : 1); b++) {
                Band *band = rs->prec[p].band + b;
                if (band->cb) for (int i = 0; i < band->nx * band->ny; i++) {
                    Segment *s = band->cb[i].first;
                    while (s) { Segment *next = s->next; jfree(j, s->data); jfree(j, s); s = next; }
                }
                jfree(j, band->cb); jfree(j, band->inc.node); jfree(j, band->zero.node);
            }
            jfree(j, rs->prec); rs->prec = NULL;
        }
        jfree(j, t->comp[c].plane); t->comp[c].plane = NULL;
    }
    jfree(j, t->packets); t->packets = NULL;
    jfree(j, t->poc); t->poc = NULL; t->poc_cap = t->npoc = 0;
}

// --- JP2 boxes and channel mapping (annex I) --------------------------------------------------
static int boxes(Jpx *j, const uint8_t *p, size_t len, const uint8_t **stream, size_t *slen, int header) {
    size_t at = 0;
    while (at < len) {
        if (len - at < 8) { if (!header && *stream) break; return -1; }   // (trailing bytes after the codestream)
        const uint8_t *b = p + at; uint64_t n = be32(b); unsigned type = be32(b + 4); size_t head = 8;
        if (n == 1) { if (len - at < 16) return -1; n = be64(b + 8); head = 16; }
        else if (!n) n = len - at;
        if (n < head) return -1;
        if (n > len - at) {   // (a cut-off file: its codestream up to the end)
            if (header || type != 0x6a703263 || *stream || len - at < head) return -1;
            n = len - at; j->damaged = 1;
        }
        const uint8_t *d = b + head; size_t size = (size_t)n - head;
        if (type == 0x6a703268 && !header) { if (boxes(j, d, size, stream, slen, 1)) return -1; } // jp2h
        else if (type == 0x6a703263 && !header) { // jp2c
            if (*stream) return -1; *stream = d; *slen = size;
        } else if (header && type == 0x636f6c72) { // colr: PDF's /ColorSpace, when given, wins
            if (size < 3) return -1;
            if (d[0] == 1) { if (size != 7) return -1; if (!j->colorspace) j->colorspace = (int)be32(d + 3); }
            else if (d[0] == 2 && size >= 3 + 128 && !j->colorspace) {
                j->icc = d + 3; j->icc_len = size - 3;
                unsigned cs = be32(d + 3 + 16); // ICC's data colour space; like nitropdf's ICC alternate
                j->colorspace = cs == 0x47524159 ? NJPX_GRAY : cs == 0x52474220 ? NJPX_SRGB : cs == 0x434d594b ? NJPX_CMYK : NJPX_UNKNOWN;
            }
        } else if (header && type == 0x70636c72) { if (j->palette) return -1; j->palette = d; j->plen = size; }
        else if (header && type == 0x636d6170) { if (j->cmap) return -1; j->cmap = d; j->mlen = size; }
        else if (header && type == 0x63646566) { if (j->cdef) return -1; j->cdef = d; j->dlen = size; }
        at += (size_t)n;
    }
    return 0;
}
static int channels(Jpx *j, njpx_image *out) {
    int n = j->nc, precision[NJPX_MAX_COMPS], sgn[NJPX_MAX_COMPS], map[NJPX_MAX_COMPS], col[NJPX_MAX_COMPS], order[NJPX_MAX_COMPS];
    size_t coff[NJPX_MAX_COMPS], rowbytes = 0; int entries = 0, columns = 0;
    // In a PDF, /ColorSpace takes precedence over JP2's colour specification, including
    // a palette. /Indexed needs the original indices, not palette-expanded RGB values.
    if (j->raw_colors) {
        if (j->cdef) {
            if (j->dlen < 2 || j->dlen != 2u + 6u * be16(j->cdef)) return -1;
            for (unsigned i = 0; i < be16(j->cdef); i++) {
                const uint8_t *d = j->cdef + 2 + 6 * i;
                unsigned ch = be16(d), type = be16(d + 2);
                if (type != 1 && type != 2) continue;
                if (j->cmap) {
                    if (j->mlen % 4 || ch >= j->mlen / 4 || j->cmap[4 * ch + 2]) return -1;
                    ch = be16(j->cmap + 4 * ch);
                }
                if (ch >= (unsigned)j->nc || be16(d + 4) || j->alpha >= 0) return -1;
                j->alpha = (int)ch; j->premult = type == 2;
            }
        }
        j->palette = j->cmap = j->cdef = NULL;
    }
    if (j->palette) {
        if (j->plen < 3) return -1;
        entries = (int)be16(j->palette); columns = j->palette[2];
        if (!entries || columns < 1 || columns > NJPX_MAX_COMPS || j->plen < 3u + columns) return -1;
        for (int c = 0; c < columns; c++) {
            unsigned b = j->palette[3 + c];
            if ((b & 127) > 15) return -1;
            coff[c] = rowbytes; rowbytes += ((b & 127) + 8) / 8;
        }
        if (j->plen != 3u + columns + (size_t)entries * rowbytes) return -1;
        // Some PDF writers omit CMAP for a single index component. Its only possible
        // palette mapping is component 0 to each column (PDF /ColorSpace still overrides it).
        if (!j->cmap) { if (j->nc != 1) return -1; n = columns; }
    }
    if (j->cmap) {
        if (!j->mlen || j->mlen % 4 || j->mlen / 4 > NJPX_MAX_COMPS) return -1;
        n = (int)(j->mlen / 4);
    }
    for (int c = 0; c < n; c++) {
        order[c] = c; map[c] = j->cmap ? (int)be16(j->cmap + 4 * c) : j->palette ? 0 : c;
        if (map[c] >= j->nc) return -1;
        col[c] = j->palette && !j->cmap ? c : -1;
        if (j->cmap) {
            unsigned type = j->cmap[4 * c + 2], pc = j->cmap[4 * c + 3];
            if (type > 1 || (!type && pc) || (type && (!j->palette || pc >= (unsigned)columns))) return -1;
            if (type) col[c] = (int)pc;
        }
        precision[c] = col[c] < 0 ? j->prec[map[c]] : (j->palette[3 + col[c]] & 127) + 1;
        sgn[c] = col[c] < 0 ? j->sign[map[c]] : j->palette[3 + col[c]] >> 7;
    }
    if (j->cdef) {
        if (j->dlen < 2 || j->dlen != 2u + 6u * be16(j->cdef)) return -1;
        int used[NJPX_MAX_COMPS] = {0}, seen[NJPX_MAX_COMPS] = {0}, alpha = -1;
        for (unsigned i = 0; i < be16(j->cdef); i++) {
            const uint8_t *d = j->cdef + 2 + 6 * i;
            int ch = (int)be16(d), type = (int)be16(d + 2), asoc = (int)be16(d + 4);
            if (ch >= n || seen[ch]++) return -1;
            if (type == 1 || type == 2) {
                if (alpha >= 0 || asoc != 0) return -1; // per-colour opacity cannot be one surface alpha
                alpha = ch; j->premult = type == 2;
            } else if (!type && asoc && asoc != 65535) {
                if (asoc > n || used[asoc - 1]++) return -1;
                order[asoc - 1] = ch;
            } else if (type != 0 && type != 65535) return -1;
        }
        // Opacity is exposed last; colour association order is honoured without duplicates.
        if (alpha >= 0) { order[n - 1] = alpha; j->alpha = n - 1; }
        memset(used, 0, sizeof(used));
        for (int c = 0; c < n; c++) { if (used[order[c]]++) return -1; }
    }
    size_t pixels = (size_t)(j->xs - j->x0) * (j->ys - j->y0);
    if (pixels * n > j->sample_limit) return -1;
    int change = n != j->nc;
    for (int c = 0; c < n; c++) if (col[c] >= 0 || map[c] != c || order[c] != c) change = 1;
    if (change) {
        uint16_t *p = jalloc(j, pixels * n * sizeof(uint16_t));
        if (!p) return -1;
        for (size_t i = 0; i < pixels; i++) for (int c = 0; c < n; c++) {
            int k = order[c], column = col[k]; unsigned v = j->output[i * j->nc + map[k]];
            if (column >= 0) {
                if (v >= (unsigned)entries) v = entries - 1;
                const uint8_t *d = j->palette + 3 + columns + v * rowbytes + coff[column];
                int b = precision[k]; v = b > 8 ? be16(d) : *d;
                v &= (1u << b) - 1;
                if (j->palette[3 + column] & 128) v ^= 1u << (b - 1);
            }
            p[i * n + c] = (uint16_t)v;
        }
        jfree(j, j->output); j->output = p;
    }
    out->width = j->xs - j->x0; out->height = j->ys - j->y0; out->ncomp = n;
    for (int c = 0; c < n; c++) out->precision[c] = precision[order[c]], out->is_signed[c] = sgn[order[c]];
    out->colorspace = j->colorspace; out->alpha = j->alpha; out->premultiplied = j->premult;
    out->samples = j->output; j->output = NULL;
    return 0;
}

// A tile's state from the main header, before its first tile-part's markers.
static int tile_setup(Jpx *j, Tile *t, unsigned index) {
    t->x0 = imax(j->x0, j->tx0 + (int)(index % j->nx) * j->tw); t->x1 = imin(j->xs, j->tx0 + (int)(index % j->nx + 1) * j->tw);
    t->y0 = imax(j->y0, j->ty0 + (int)(index / j->nx) * j->th); t->y1 = imin(j->ys, j->ty0 + (int)(index / j->nx + 1) * j->th);
    t->layers = j->layers; t->order = j->order; t->mct = j->mct; t->flags = j->flags;
    memcpy(t->coding, j->coding, sizeof(j->coding));
    for (int c = 0; c < j->nc; c++) t->coding[c].coc = t->coding[c].qcc = 0;   // (a tile's COD / QCD win over them)
    if (!(t->poc = jalloc(j, POC_LIMIT * sizeof(Progression)))) return -1;
    t->poc_cap = POC_LIMIT; t->npoc = j->npoc; memcpy(t->poc, j->poc, sizeof(j->poc));
    return 0;
}

int njpx_decode(const uint8_t *data, size_t len, unsigned flags, njpx_image *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out)); out->alpha = -1;
    if (!data || len < 4 || (flags & ~(NJPX_RAW_COLORS | NJPX_SINGLE_THREAD | NJPX_IMAGE | NJPX_REDUCE(7)))) return -1;
    Jpx j = {0}; j.alpha = -1; j.raw_colors = (flags & NJPX_RAW_COLORS) != 0; j.serial = (flags & NJPX_SINGLE_THREAD) != 0;
    j.mem_limit = flags & NJPX_IMAGE ? MEM_LIMIT * 4 : MEM_LIMIT; j.sample_limit = flags & NJPX_IMAGE ? SAMPLE_LIMIT * 16 : SAMPLE_LIMIT;
    j.item_limit = flags & NJPX_IMAGE ? ITEM_LIMIT * 4u : ITEM_LIMIT;
    j.reduce = (int)(flags >> 8 & 7);
    const uint8_t *stream = data; size_t slen = len;
    if (be16(data) != 0xff4f) {
        if (len < 12 || be32(data) != 12 || be32(data + 4) != 0x6a502020 || be32(data + 8) != 0x0d0a870a) return -1;
        stream = NULL;
        if (boxes(&j, data, len, &stream, &slen, 0) || !stream || slen < 4) return -1;
    }
    if (be16(stream) != 0xff4f) return -1;
    // A viewer shows what it can: a truncated codestream, a damaged tile-part or packet ends that
    // tile's reading (Psot finds the next tile-part), and the tiles are decoded from the packets read;
    // a tile never reached stays mid grey (no coefficients). The main header must be whole.
    const uint8_t *p = stream + 2, *end = stream + slen;
    int rc = -1;
    while ((size_t)(end - p) >= 2) {
        const uint8_t *start = p; unsigned m = be16(p); p += 2;
        if (m == 0xffd9) break;
        if ((size_t)(end - p) < 2) goto cut;
        unsigned n = be16(p); if (n < 2 || n > (size_t)(end - p)) goto cut;
        const uint8_t *d = p + 2; p += n;
        if (m != 0xff90) {
            if (j.tiles) goto cut;
            if (marker(&j, NULL, m, d, n - 2)) goto done;
            continue;
        }
        if (!j.siz || !j.layers || n != 10) goto cut;
        if (!j.tiles) {
            j.tiles = jalloc(&j, (size_t)j.nx * j.ny * sizeof(Tile));
            j.ox0 = cshift(j.x0, j.reduce), j.oy0 = cshift(j.y0, j.reduce), j.oxs = cshift(j.xs, j.reduce), j.oys = cshift(j.ys, j.reduce);
            if (j.oxs <= j.ox0 || j.oys <= j.oy0) goto done;   // (reduced to nothing: an offset grid's edges round together)
            j.output = jalloc(&j, (size_t)(j.oxs - j.ox0) * (j.oys - j.oy0) * j.nc * sizeof(uint16_t));
            if (!j.tiles || !j.output) goto done;
        }
        unsigned index = be16(d), part = d[6]; size_t psot = be32(d + 2);
        if (index >= (unsigned)(j.nx * j.ny) || (psot && psot < 14)) goto cut;
        // (cut off: the tile-part up to the end of the data)
        const uint8_t *partend = psot > (size_t)(end - start) ? (j.damaged = 1, end) : psot ? start + psot : end - 2;
        if (partend < p) goto cut;
        Tile *t = j.tiles + index;
        // Some Adobe writers put 5 in TNsot for six resolution tile-parts. Treat the
        // declared count as advisory; sequence numbers, lengths and packets still check.
        // A writer may finish a tile with empty tile-parts after its last packet.
        // A tile-part out of sequence (one lost) ends the tile's reading like a damaged one.
        if (t->broken || part != (unsigned)t->parts) goto broken;
        if (!t->parts && tile_setup(&j, t, index)) goto done;
        t->poc_part = 0;
        int have_poc = 0;
        while ((size_t)(partend - p) >= 2 && be16(p) != 0xff93) {
            unsigned tm = be16(p); p += 2;
            if ((size_t)(partend - p) < 2) goto broken;
            unsigned tn = be16(p); if (tn < 2 || tn > (size_t)(partend - p)) goto broken;
            if (t->started && tm != 0xff64 && tm != 0xff58 && tm != 0xff5f) goto broken;
            // the tile's first POC replaces the main header's; those of its later tile-parts are added (A.6.6)
            if (tm == 0xff5f && !t->own_poc) { t->npoc = 0; t->own_poc = 1; }
            if (tm == 0xff5f) have_poc = 1;
            if (marker(&j, t, tm, p + 2, tn - 2)) goto broken;
            p += tn;
        }
        if ((size_t)(partend - p) < 2 || be16(p) != 0xff93) goto broken;
        p += 2;
        if (!t->started) { if (tile_new(&j, t)) goto broken; }
        else if (have_poc) packet_order(&j, t);
        while (p < partend) {
            if (t->next >= t->available) goto broken;
            int e = packet(&j, t, &t->packets[t->next++], &p, partend);
            if (e == -2) goto done;   // (unsupported, not damaged)
            if (e) goto broken;
        }
        t->parts++;
        if (t->next == t->npackets) t->done = 1;   // (decoded below, once all are read)
        continue;
    broken:
        t->broken = 1; j.damaged = 1; p = partend;
    }
    goto parsed;
cut:
    if (!j.tiles) goto done;
    j.damaged = 1;
parsed:
    if (!j.tiles) goto done;
    {   // Tiles never reached (or whose first tile-part's header was damaged): from the main header,
        // without coefficients. None reached at all: nothing to show.
        int any = 0;
        for (int i = 0; i < j.nx * j.ny; i++) {
            Tile *t = j.tiles + i;
            if (!t->done) j.damaged = 1;
            if (t->started) { any = 1; continue; }
            tile_free(&j, t); memset(t, 0, sizeof(*t));
            if (tile_setup(&j, t, (unsigned)i) || tile_new(&j, t)) goto done;
        }
        if (!any) goto done;
    }
    {   // The tiles: many of them at once, each on one worker (small ones kept few workers busy
        // inside); a few one after the other, each in parallel inside
        int ntiles = j.nx * j.ny, error = 0, *err = &error;
        Jpx *jp = &j;
        nitro_body one = ^(size_t i) {
            if (!__atomic_load_n(err, __ATOMIC_RELAXED) && tile_decode(jp, jp->tiles + i)) __atomic_store_n(err, 1, __ATOMIC_RELAXED);
            tile_free(jp, jp->tiles + i);
        };
        if (!j.serial && ntiles > 1 && ntiles >= nitro_ncpu() / 2) nitro_parallel((size_t)ntiles, one);
        else for (int i = 0; i < ntiles; i++) one((size_t)i);
        if (error) goto done;
    }
    j.x0 = j.ox0, j.y0 = j.oy0, j.xs = j.oxs, j.ys = j.oys;   // (from here the output's grid)
    // Expand sub-sampled components only after all tiles have supplied their grid points:
    // a pixel just across an odd tile boundary can use a sample from the preceding tile.
    for (int c = 0; c < j.nc; c++) {
        if (j.dx[c] == 1 && j.dy[c] == 1) continue;
        int cx0 = cdiv(j.x0, j.dx[c]), cy0 = cdiv(j.y0, j.dy[c]), w = j.xs - j.x0;
        if ((int64_t)cx0 * j.dx[c] >= j.xs || (int64_t)cy0 * j.dy[c] >= j.ys) goto done;   // (none of its samples on the grid: reduced)
        for (int y = j.y0; y < j.ys; y++) for (int x = j.x0; x < j.xs; x++) {
            int sx = imax(cx0, x / j.dx[c]) * j.dx[c] - j.x0;
            int sy = imax(cy0, y / j.dy[c]) * j.dy[c] - j.y0;
            j.output[((size_t)(y - j.y0) * w + x - j.x0) * j.nc + c] = j.output[((size_t)sy * w + sx) * j.nc + c];
        }
    }
    rc = channels(&j, out);
    if (!rc) { out->icc = j.icc; out->icc_len = j.icc_len; out->damaged = j.damaged; }
done:
    if (j.tiles) for (int i = 0; i < j.nx * j.ny; i++) tile_free(&j, j.tiles + i);
    jfree(&j, j.tiles); jfree(&j, j.output);
    return rc;
}
void njpx_free(njpx_image *image) {
    if (image) { if (image->samples) free((size_t *)image->samples - 1); memset(image, 0, sizeof(*image)); image->alpha = -1; }
}

int njpx_size(const uint8_t *data, size_t len, int *width, int *height) {
    if (!data || len < 12) return -1;
    const uint8_t *s = data; size_t n = len;
    if (be16(data) != 0xff4f) {   // a JP2 file: its codestream box (which may go on beyond what was given)
        if (be32(data) != 12 || be32(data + 4) != 0x6a502020 || be32(data + 8) != 0x0d0a870a) return -1;
        size_t at = 0; s = NULL;
        while (len - at >= 8) {
            uint64_t size = be32(data + at); size_t head = 8;
            if (size == 1) { if (len - at < 16) return -1; size = be64(data + at + 8); head = 16; }
            if (be32(data + at + 4) == 0x6a703263) {   // (its declared size, or the rest when it is 0 or goes beyond)
                if (size && size < head) return -1;   // (smaller than its own header: boxes() rejects it too)
                s = data + at + head; n = len - at - head;
                if (size >= head && size <= len - at) n = (size_t)size - head;
                break;
            }
            if (!size || size < head || size > len - at) return -1;
            at += (size_t)size;
        }
        if (!s) return -1;
    }
    if (n < 24 || be16(s) != 0xff4f || be16(s + 2) != 0xff51) return -1;
    uint32_t xs = be32(s + 8), ys = be32(s + 12), x0 = be32(s + 16), y0 = be32(s + 20);
    if (xs <= x0 || ys <= y0 || xs - x0 > INT_MAX || ys - y0 > INT_MAX) return -1;
    *width = (int)(xs - x0); *height = (int)(ys - y0);
    return 0;
}

int njpx_bgra(const njpx_image *im, uint8_t *bgra, size_t pitch) {
    if (!im || !im->samples || !bgra || im->width <= 0 || im->height <= 0 || pitch < (size_t)im->width * 4) return -1;
    int n = im->ncomp, a = im->alpha, colors = n - (a >= 0), ch[3] = {0, 0, 0}, k = 0;
    if (a >= n || (colors != 1 && colors != 3)) return -1;
    if (im->colorspace == NJPX_GRAY ? colors != 1 : im->colorspace == NJPX_SRGB || im->colorspace == NJPX_SYCC ? colors != 3 : im->colorspace != NJPX_UNKNOWN) return -1;
    for (int c = 0; c < n && k < colors; c++) if (c != a) ch[k++] = c;
    if (colors == 1) ch[1] = ch[2] = ch[0];
    // each channel's values to 8 bits (rounded): a table for up to 12 bits, the shift and rounding beyond
    uint8_t *lut[4] = {NULL, NULL, NULL, NULL}; int prec[4], src[4] = {ch[0], ch[1], ch[2], a};
    for (int c = 0; c < 4; c++) {
        prec[c] = src[c] >= 0 ? im->precision[src[c]] : 8;
        if (prec[c] < 1 || prec[c] > 16) { for (int d = 0; d < c; d++) free(lut[d]); return -1; }
        if (prec[c] == 8 || prec[c] > 12) continue;
        uint32_t max = (1u << prec[c]) - 1;
        lut[c] = malloc(max + 1);
        if (!lut[c]) { for (int d = 0; d < c; d++) free(lut[d]); return -1; }
        for (uint32_t v = 0; v <= max; v++) lut[c][v] = (uint8_t)((v * 255 + max / 2) / max);
    }
    int ycc = im->colorspace == NJPX_SYCC, premult = im->premultiplied, w = im->width, h = im->height;
    int mid[3];   // (sYCC: the chroma's zero, 2^(precision - 1), on the 8-bit scale its samples go to)
    for (int c = 1; c < 3; c++) {
        unsigned max = (1u << prec[c]) - 1, half = 1u << (prec[c] - 1);
        mid[c] = prec[c] == 8 ? 128 : lut[c] ? lut[c][half] : (int)((half * 255u + max / 2) / max);
    }
    const int *mp = mid;
    const uint16_t *samples = im->samples;
    uint8_t **lp = lut; const int *pp = prec, *sp = src;
    int groups = h >= 64 ? imin(64, cdiv(h, 16)) : 1;
    nitro_body rows = ^(size_t g) {
        for (int y = part(h, g, groups), y1 = part(h, g + 1, groups); y < y1; y++) {
            const uint16_t *s = samples + (size_t)y * w * n;
            uint8_t *o = bgra + (size_t)y * pitch;
            for (int x = 0; x < w; x++, s += n, o += 4) {
                int v[4] = {0, 0, 0, 255};
                for (int c = 0; c < 4; c++) {
                    if (sp[c] < 0) continue;
                    unsigned t = s[sp[c]];
                    unsigned max = (1u << pp[c]) - 1;
                    if (t > max) t = max;
                    v[c] = pp[c] == 8 ? (int)t : lp[c] ? lp[c][t] : (int)((t * 255u + max / 2) / max);
                }
                if (ycc) {   // (full range, the chroma around 128)
                    int Y = v[0], cb = v[1] - mp[1], cr = v[2] - mp[2];
                    int r = Y + ((91881 * cr + 32768) >> 16), gg = Y - ((22554 * cb + 46802 * cr + 32768) >> 16), b = Y + ((116130 * cb + 32768) >> 16);
                    v[0] = nitro_clamp8(r), v[1] = nitro_clamp8(gg), v[2] = nitro_clamp8(b);
                }
                if (v[3] < 255 && !premult) v[0] = nitro_mul255(v[0], v[3]), v[1] = nitro_mul255(v[1], v[3]), v[2] = nitro_mul255(v[2], v[3]);
                o[0] = (uint8_t)v[2], o[1] = (uint8_t)v[1], o[2] = (uint8_t)v[0], o[3] = (uint8_t)v[3];
            }
        }
    };
    nitro_parallel((size_t)groups, rows);
    for (int c = 0; c < 4; c++) free(lut[c]);
    return 0;
}

