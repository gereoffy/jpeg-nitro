// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitrotiff: decodes the image of a TIFF file (its first full-size one) into 8-bit BGRX,
// written from the TIFF 6.0 specification, without dependencies. Strips and tiles are decoded in
// parallel, an uncompressed image is converted straight from the file, in parallel too.
//
// Compression: none, PackBits, LZW, Deflate (through nitropng's inflate), each with the
// horizontal predictor; CCITT G3 (MH, T.4 1D / 2D) and G4 (T.6) for bilevel images; JPEG (TIFF
// Technical Note 2, compression 7: every strip / tile a JPEG, with the shared JPEGTables; the old
// compression 6 where JPEGInterchangeFormat points to a whole JPEG): grey, RGB or YCbCr, with an alpha,
// in planes of their own too, 8 or 12-bit (nitrojpeg) and lossless (nitrodng's decoder); JPEG 2000
// (34712: a codestream a strip / tile, nitrojpx). An uncompressed
// image said to be 16-bit whose strips hold exactly 8 bits a sample is read as 8-bit.
// Samples: 1 / 2 / 4 / 8 / 16-bit gray (black or white is zero) and palette (up to 8 bits),
// 8 / 16-bit RGB and CMYK (naive conversion, no profile); an alpha channel (associated or not)
// is applied over black; chunky or planar. The 16-bit samples are rounded to 8 bits.
// Not handled (returns an error: the viewers use the system's decoder): YCbCr without JPEG,
// floating point and 32-bit samples, BigTIFF.
#ifndef NITROTIFF_H
#define NITROTIFF_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int pages, page;     // the file's pages, the one read (from 0)
    int width, height;
    int orientation;     // EXIF-style 1..8
    const uint8_t *icc;  // its ICC profile (InterColorProfile) in the file, or NULL
    size_t icc_len;
    // internal
    int le;              // little-endian ("II")
    int bps, spp, color, alpha;   // bits per sample, samples per pixel, colour samples, 1 associated / 2 unassociated alpha
    int photometric, compression, predictor, planar, fillorder, t4options;
    int tiled, cw, ch;   // chunk (strip / tile) size; strips: cw = width, ch = rows per strip
    int across, down, nchunks;     // chunks per plane: across x down; all: x samples when planar
    uint32_t off_pos, off_type, cnt_pos, cnt_type;   // StripOffsets / TileOffsets and the byte counts
    uint32_t cmap_pos;   // ColorMap: 3 x 2^bps SHORTs
    uint32_t jtab_pos, jtab_len;   // JPEG: JPEGTables (the strips' shared tables), if any
    uint32_t jif_pos, jif_len;     // compression 6: the whole JPEG (JPEGInterchangeFormat)
} nt_info;

// Parses the TIFF structure of page `page` (from 0; a reduced-resolution image in the chain, a preview, is not a
// page; past the last: the last). info->pages, info->page: how many there are, the one read (set also when this
// one cannot be decoded). Returns 0 if nitrotiff can decode the image.
int nt_read_info(const uint8_t *data, size_t len, nt_info *info, int page);

// Decodes it into B G R X pixels (width x height, pitch bytes per row; transparent areas black).
// nthreads 1: on the calling thread, else in parallel. Returns 0 on success.
int nt_decode(const uint8_t *data, size_t len, const nt_info *info, uint8_t *bgrx, size_t pitch, int nthreads);

// CCITT G3 / G4 data as a PDF's CCITTFaxDecode gives it (nitropdf): k < 0 G4, 0 G3 one-dimensional,
// > 0 G3 two-dimensional; black_is_1: a black pixel is 1 (else 0); byte_align: each row's code starts
// on a byte (/EncodedByteAlign). rows x columns pixels into rows of packed bits, prow bytes apart (a
// damaged row and the rest: white). Returns 0 on success.
int nt_ccitt(const uint8_t *data, size_t len, int k, int columns, int rows, int black_is_1, int byte_align, uint8_t *dst, size_t prow);
// The same, telling more: done (if not NULL) the rows read whole (those after them are white); -2: out of memory.
int nt_ccitt_rows(const uint8_t *data, size_t len, int k, int columns, int rows, int black_is_1, int byte_align, uint8_t *dst,
                  size_t prow, int *done);

// The size of the first image from its directory alone (for a window size before the whole file is
// read; the directory of a Photoshop TIFF is at its end): dir holds the n bytes at the directory's
// offset, le as in the header. Returns 0 if it found them.
int nt_dir_size(const uint8_t *dir, size_t n, int le, int *width, int *height, int *orientation);

#endif
