// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitropcx: decodes a PCX image (ZSoft PC Paintbrush: the DOS era's paintings, screenshots, scans) into
// 8-bit BGRX, written from ZSoft's technical reference, without dependencies. The run-length data is
// walked once for where each band of rows starts in it (a run may go on into the next row), then the
// bands are decoded and converted in parallel.
//
// Pixels: 1 / 2 / 4 / 8 bits in 1 .. 4 planes, up to 256 colours, and 24-bit RGB in three 8-bit planes
// (a fourth one: alpha, applied over black). Uncompressed files too. The colours:
// - 1 bit: black and white (the header's palette is left alone, as every reader does)
// - 2 bits, one plane (CGA): the header's four colours when it holds four different ones (and its version
//   is not 0 or 3), else the CGA meaning of its bytes: the background in the upper half of byte 16, the
//   palette (green / red / brown or cyan / magenta / white, dim or bright) in byte 19 (PaletteInfo 0) or
//   from the second colour's green and blue (PC Paintbrush IV)
// - up to 16 colours: the header's palette; the standard EGA one for version 0 and 3 (no palette) or an
//   empty one
// - 256 colours: the VGA palette after the image data (0x0C, then 768 bytes, right after the data or at the
//   end of the file), grey without one
// A damaged file is shown as far as it goes: the rows the data does not reach are black, as are the
// pixels past BytesPerLine when it is too short for the width.
#ifndef NITROPCX_H
#define NITROPCX_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int width, height;   // Xmax - Xmin + 1, Ymax - Ymin + 1
    int bits, planes;    // bits per pixel in a plane (1, 2, 4, 8), planes (1 .. 4)
    int bpl;             // bytes in a row of a plane (BytesPerLine)
    int version, rle, palinfo;
} npcx_info;

// Reads the 128-byte header. Returns 0 if it is a PCX header nitropcx decodes.
int npcx_read_info(const uint8_t *data, size_t len, npcx_info *info);

// Decodes it into B G R X pixels (width x height, pitch bytes per row). nthreads 1: on the calling
// thread, else in parallel; *bands (if not NULL): the bands of rows it was decoded in. Returns 0 on success,
// 1 when the file is damaged (cut off, rows shorter than the width: what is missing is black), -1: out of
// memory.
int npcx_decode(const uint8_t *data, size_t len, const npcx_info *info, uint8_t *bgrx, size_t pitch, int nthreads,
                int *bands);

#endif
