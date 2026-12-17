// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// nitro_mq: the MQ decoder (ITU-T T.88 annex E, the same coder as ITU-T T.800 annex C), the binary
// adaptive arithmetic coder of JBIG2's generic, refinement and text regions (nitrojbig2) and of
// JPEG 2000's code-blocks (nitrojpx). A context is a byte: its index << 1 | its MPS. Header only (C).
#pragma once
#include <stddef.h>
#include <stdint.h>

// Table E.1: Qe, the next index after an MPS and after an LPS, the MPS switch
static const struct { uint16_t qe; uint8_t nmps, nlps, sw; } MQ_QE[47] = {
    {0x5601, 1, 1, 1},   {0x3401, 2, 6, 0},   {0x1801, 3, 9, 0},   {0x0AC1, 4, 12, 0},  {0x0521, 5, 29, 0},
    {0x0221, 38, 33, 0}, {0x5601, 7, 6, 1},   {0x5401, 8, 14, 0},  {0x4801, 9, 14, 0},  {0x3801, 10, 14, 0},
    {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0}, {0x1C01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1},
    {0x5401, 16, 14, 0}, {0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
    {0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0}, {0x1C01, 25, 22, 0},
    {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0}, {0x1201, 29, 26, 0}, {0x1101, 30, 27, 0},
    {0x0AC1, 31, 28, 0}, {0x09C1, 32, 29, 0}, {0x08A1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0},
    {0x02A1, 36, 33, 0}, {0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
    {0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0}, {0x0005, 45, 42, 0},
    {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0},
};

// (C is kept inverted, as T.88's software conventions allow: the decisions are the same.)
typedef struct {
    const uint8_t *p, *end;   // B, the byte at p (0xFF past the end)
    uint32_t c, a;
    int ct;
} Mq;

static inline unsigned mq_at(const Mq *m, const uint8_t *p) { return p < m->end ? *p : 0xff; }

static void mq_bytein(Mq *m) {   // (figure E.19)
    if (mq_at(m, m->p) == 0xff) {
        unsigned b1 = mq_at(m, m->p + 1);
        if (b1 > 0x8f)
            m->ct = 8;   // (a marker: 1 bits from here)
        else {
            m->p++;
            m->c += 0xfe00 - (b1 << 9);
            m->ct = 7;
        }
    } else {
        m->p++;
        m->c += 0xff00 - (mq_at(m, m->p) << 8);
        m->ct = 8;
    }
}

static inline void mq_init(Mq *m, const uint8_t *p, const uint8_t *end) {   // (figure E.20)
    m->p = p, m->end = end;
    m->c = (mq_at(m, p) ^ 0xff) << 16;
    mq_bytein(m);
    m->c <<= 7;
    m->ct -= 7;
    m->a = 0x8000;
}

// A decision in the context cx. (figures E.15 to E.18)
static inline int mq_decode(Mq *m, uint8_t *cx) {
    unsigned i = *cx >> 1, mps = *cx & 1, qe = MQ_QE[i].qe;
    int d;
    m->a -= qe;
    if ((m->c >> 16) < m->a) {
        if (m->a & 0x8000) return (int)mps;
        if (m->a < qe) {
            d = 1 - (int)mps;
            *cx = (uint8_t)(MQ_QE[i].nlps << 1 | (mps ^ MQ_QE[i].sw));
        } else {
            d = (int)mps;
            *cx = (uint8_t)(MQ_QE[i].nmps << 1 | mps);
        }
    } else {
        m->c -= m->a << 16;
        if (m->a < qe) {
            m->a = qe;
            d = (int)mps;
            *cx = (uint8_t)(MQ_QE[i].nmps << 1 | mps);
        } else {
            m->a = qe;
            d = 1 - (int)mps;
            *cx = (uint8_t)(MQ_QE[i].nlps << 1 | (mps ^ MQ_QE[i].sw));
        }
    }
    do {
        if (!m->ct) mq_bytein(m);
        m->a <<= 1;
        m->c <<= 1;
        m->ct--;
    } while (!(m->a & 0x8000));
    return d;
}
