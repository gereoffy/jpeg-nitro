// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitrodng: develops the raw image of a DNG file (Adobe Digital Negative) into 8-bit sRGB,
// written from the DNG specification, without dependencies.
//
// Raw data: uncompressed (8 / 16 bit, with a linearization table) or lossless JPEG
// (ITU-T T.81 process 14, predictors 1-7, tiles or strips decoded in parallel); a 2x2
// Bayer CFA. Then: black / white levels, the camera's white balance (AsShotNeutral),
// demosaicing (Malvar-He-Cutler), the colour matrix (ColorMatrix for D65) to linear
// sRGB, BaselineExposure, the sRGB curve; the default crop. A plain development, like a
// raw converter's defaults without noise reduction or lens corrections (OpcodeLists).
// Not handled (returns an error): linear (demosaiced) DNGs, other CFA layouts, lossy
// JPEG / deflate compression, floating point data.
//
// Panasonic's RW2 is developed the same way, raw formats 4 - 8 (Lumix cameras from 2008 on): 4 as dcraw
// reads it, 5 - 8 as rawspeed does (8: Huffman-coded strips, decoded in parallel); its sensor tags give
// the levels, the camera's white balance and the crop; it has no colour matrix, one (the DC-GX9's)
// serves every camera. Other RW2 formats return an error (nitrojpeg shows the 1920-pixel JPEG in the
// file).
//
// So is a Sony ARW of the "compressed RAW" (one byte a sample: 16 samples of a colour in 16 bytes, then the
// file's tone curve; the cameras' usual raw), as dcraw and rawspeed read it: the levels and the camera's white
// balance from its encrypted SR2 directory, one colour matrix for every camera; the uncompressed ones too (16-bit,
// or the older cameras' 12-bit packed). The lossless ARWs (JPEG tiles) and the A100 - A350's ARW 1 return an
// error. The older cameras store only a 1616 x 1080 JPEG, the newer ones a full-size one: kind tells the caller it
// may prefer that.
#ifndef NITRODNG_H
#define NITRODNG_H

#include <stddef.h>
#include <stdint.h>

enum { NDNG_DNG, NDNG_RW2, NDNG_ARW };

typedef struct {
    int kind;            // NDNG_DNG, NDNG_RW2 or NDNG_ARW
    int width, height;   // the developed image (the default crop), before rotation
    int orientation;     // EXIF-style 1..8
    float ev;            // exposure correction in stops: set by the caller after ndng_read_info (0: none)
    int half;            // developed at half the size (ndng_half)
    // internal
    int raw_w, raw_h;    // the raw IFD's image
    int area[4];         // active area: top, left, bottom, right
    int crop[4];         // default crop within it: x, y, w, h
    int compression, bps, cfa[4];   // cfa: colour (0 R, 1 G, 2 B) of the 2x2 positions
    int tile_w, tile_h, ntiles;      // (strips: tile_w = raw_w, tile_h = rows per strip)
    uint32_t tile_off_pos, tile_cnt_pos, tile_off_type, tile_cnt_type;
    int big_endian;
    float black[4], white;           // per 2x2 position
    uint32_t delta_h[3], delta_v[3]; // BlackLevelDeltaH / V (per column / row of the active area): type, count, pos
    float neutral[3];                // AsShotNeutral
    float cam_xyz[9];                // ColorMatrix (XYZ to camera) for D65
    float exposure;                  // BaselineExposure (stops)
    const uint8_t *lin;              // LinearizationTable (SHORTs) and its length
    int lin_n;
    uint32_t raw_off;                // an RW2 / ARW: where its raw data starts; an RW2's raw format (4 .. 8)
    int pana_fmt;
    int sony_fmt;                    // an ARW: 0 compressed (a byte a sample), 1 16-bit, 2 12-bit packed
    uint16_t sony_knee[4];           // its tone curve's knees (SubIFD tag 0x7010; compressed)
} ndng_info;

// Parses the TIFF / DNG structure. Returns 0 if nitrodng can develop the raw image.
int ndng_read_info(const uint8_t *data, size_t len, ndng_info *info);

// For an image larger than the GPU allows (an S1R's 187 MP): developed at half the size, each 2 x 2 block of
// samples a pixel (no demosaicing). Call after ndng_read_info: width and height become half.
static inline void ndng_half(ndng_info *in) {
    in->half = 1;
    in->width = in->crop[2] / 2;
    in->height = in->crop[3] / 2;
}

// Develops it into 8-bit sRGB pixels, B G R X order (width x height, pitch bytes per row).
// nthreads 1: on the calling thread, else in parallel. *nbands (if not NULL): the pieces its raw data was
// decoded in (a DNG's tiles or strips, or the parts of a long lossless JPEG scan; an RW2's bands of rows or
// strips). Returns 0 on success, 1: an RW2 whose data is cut off (developed as far as it goes, the rest
// black), -1: failed.
int ndng_decode(const uint8_t *data, size_t len, const ndng_info *info, uint8_t *bgrx, size_t pitch, int nthreads,
                int *nbands);

// ---------------------------------------------------------------------------
// The lossless JPEG decoder by itself (T.81 process 14: Huffman coded, predictors 1-7, 2..16 bits,
// 1..4 components without subsampling, restart intervals), for the other formats that have such
// pictures (DICOM: nitrodicom).

// The frame header of a lossless JPEG: its size, components and sample precision. -1: not one
// (another JPEG process, or no JPEG).
int ndng_ljpeg_info(const uint8_t *d, size_t n, int *w, int *h, int *nc, int *prec);

// Decodes one lossless JPEG into out (tw x th samples, row stride ostride): its samples, the
// components of a pixel one after the other, fill the tile row by row (a DNG's JPEG row may hold
// one or two raw rows; w * nc * h may be less than tw * th: the last strip). Returns 0 on success.
// flags: NDNG_LJPEG_PARALLEL: a long scan is decoded in parallel. NDNG_LJPEG_SIGNED: the file of an
// encoder that took 16-bit samples for signed numbers when it predicted from them (the predictors
// that halve, 5 - 7, then give other values than the standard's, and a standard decoder gets noise:
// medical images of signed values): decoded as that encoder meant it, the samples come with their
// top bit flipped (flip it back).
enum { NDNG_LJPEG_PARALLEL = 1, NDNG_LJPEG_SIGNED = 2 };
int ndng_ljpeg_decode(const uint8_t *d, size_t n, uint16_t *out, int tw, int th, size_t ostride, int flags);

#endif
