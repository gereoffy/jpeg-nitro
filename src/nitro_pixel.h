// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// nitro_pixel.h: the small integer arithmetic of the pixel loops, written once for the decoders
// and the drawings' readers. All inline: they are single expressions of inner loops. For C and C++.
#pragma once
#include <stddef.h>
#include <stdint.h>

// the smaller and the larger of two ints; a / b rounded up (a >= 0, b > 0)
static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline int cdiv(int a, int b) { return (int)(((int64_t)a + b - 1) / b); }

// c * a / 255, rounded: a sample (0 .. 255) under an alpha or a coverage of 0 .. 255
static inline int nitro_mul255(int c, int a) { return (c * a + 127) / 255; }
// an int cut to 0 .. 255
static inline uint8_t nitro_clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
// a 16-bit sample as 8 bits, rounded (a multiplication once compiled: faster than a 64 KB table, measured)
static inline int nitro_to8(int v16) { return (v16 * 255 + 32767) / 65535; }
// sample i of a row of 1-, 2- or 4-bit samples, the leftmost one in a byte's high bits
static inline unsigned nitro_bits_at(const uint8_t *row, size_t i, int bits) {
    size_t bit = i * (size_t)bits;
    return row[bit >> 3] >> (8 - bits - (int)(bit & 7)) & ((1u << bits) - 1);
}
