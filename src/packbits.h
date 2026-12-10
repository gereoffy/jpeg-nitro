// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// packbits.h (internal): PackBits run-length decoding - shared by nitrotiff (compression 32773), nitropsd (RLE rows)
// and nitrodicom (RLE segments). Forgiving (show what can be decoded): a run is cut where the output or the input
// ends, and what no run reaches is set to zero. Header-only.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// s[0..sl) into dl samples at d, each step bytes after the one before (1: contiguous; DICOM puts the bytes of a
// sample apart). Returns 0 when the data filled the output exactly and was used up, 1 when not (damaged or cut off:
// the output is still all written).
static inline int packbits(const uint8_t *s, size_t sl, uint8_t *d, size_t dl, size_t step) {
    size_t i = 0, o = 0;
    int cut = 0;
    while (i < sl && o < dl) {
        int n = (int8_t)s[i++];
        if (n >= 0) {   // n + 1 literal bytes
            size_t want = (size_t)n + 1, c = want < dl - o ? want : dl - o;
            if (c > sl - i) c = sl - i;
            cut |= c != want;
            if (step == 1) memcpy(d + o, s + i, c);
            else for (size_t k = 0; k < c; k++) d[(o + k) * step] = s[i + k];
            o += c;
            i += c < want ? sl - i : want;   // (cut short: nothing after it is read)
        } else if (n != -128) {   // the next byte 1 - n times
            if (i >= sl) { cut = 1; break; }
            size_t want = (size_t)(1 - n), c = want < dl - o ? want : dl - o;
            cut |= c != want;
            uint8_t v = s[i++];
            if (step == 1) memset(d + o, v, c);
            else for (size_t k = 0; k < c; k++) d[(o + k) * step] = v;
            o += c;
        }   // (-128: nothing)
    }
    int bad = cut || o != dl || i != sl;
    if (step == 1) memset(d + o, 0, dl - o);
    else for (; o < dl; o++) d[o * step] = 0;
    return bad;
}
