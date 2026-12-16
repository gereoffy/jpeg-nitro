// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// nitro_pixel.h: the small integer arithmetic of the pixel loops, written once for the decoders
// and the drawings' readers. All inline: they are single expressions of inner loops. For C and C++.
#pragma once
#include <stddef.h>
#include <stdint.h>

// c * a / 255, rounded: a sample (0 .. 255) under an alpha or a coverage of 0 .. 255
static inline int nitro_mul255(int c, int a) { return (c * a + 127) / 255; }
// an int cut to 0 .. 255
static inline uint8_t nitro_clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
