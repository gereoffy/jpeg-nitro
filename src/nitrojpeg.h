// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitrojpeg: multi-threaded decoding of a *single* baseline or progressive JPEG image into
// planar Y/Cb/Cr, with no external dependencies (C, pthreads, AVX2 / NEON).
//
// A baseline JPEG is one long Huffman-coded bitstream, so normal decoders
// (libjpeg-turbo included) run on one core. nitrojpeg decodes it in parallel:
//   * files without restart markers: the stream is cut into many chunks and
//     every thread starts decoding at an arbitrary byte offset. Huffman codes
//     self-synchronise after a few MCUs; a stitching pass (in order) finds
//     where each chunk meets the true decoding path, which gives its MCU
//     index and DC offset. Coefficients are decoded exactly once and the
//     IDCT runs as soon as a chunk is stitched, while it is still in cache;
//   * files with restart markers: intervals are decoded in parallel;
//   * progressive files: the scans run as a pipeline, each a few MCU rows behind
//     the scans it depends on, the IDCT behind the last ones.
// The IDCT is libjpeg's ISLOW algorithm, so the output is bit-identical to it.
//
// 12-bit sequential JPEGs (DICOM's lossy ones): nj_decode_planes16, the same engine with a 12-bit IDCT.
// Not handled (returns an error, use another decoder): arithmetic, 12-bit progressive,
// lossless, multi-scan baseline, damaged or cut-off streams. Four components (CMYK / YCCK) and
// R G B ones are decoded as stored: the caller converts them (nj_info.ncomp, .adobe, .rgb).
// Progressive files without their last scans (previews) are decoded as they
// are, without libjpeg's block smoothing.
// Built with -DNJ_REFERENCE it also contains the old libjpeg-turbo based
// engine and BGRX output, for comparison and testing.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int width, height;
    int ncomp;                  // 1 (gray), 3 (YCbCr) or 4 (CMYK / YCCK: not for the viewers' YUV path)
    int adobe;                  // its Adobe APP14 transform: -1 none, 0 none (RGB / CMYK), 1 YCbCr, 2 YCCK
    int h[4], v[4];             // sampling factors (frame component order)
    int hmax, vmax;
    int mcus_per_row, mcu_rows; // MCU grid
    int plane_w[4], plane_h[4]; // padded plane size in samples (raw output)
    int restart_interval;       // DRI, 0 if none
    int orientation;            // EXIF orientation 1..8
    int supported;              // 1: nj_decode_* can handle it (else use a fallback)
    int rgb;                    // 1: not "supported" only because its 3 components are R G B, not Y Cb Cr (Adobe's
                                // transform 0, or the component ids 'R' 'G' 'B'): nj_decode_planes decodes it too
    int bits;                   // sample precision: 8, or 12 (then supported and rgb are 0: nj_decode_planes16)
} nj_info;

// how a decode went about its file (nj_stats.mode)
enum { NJ_MODE_SINGLE = 0, NJ_MODE_RST = 1, NJ_MODE_SPLIT = 2, NJ_MODE_PROG = 3 };

typedef struct {
    double scan_ms;   // marker scan + unstuffing
    double sync_ms;   // speculative Huffman decode + stitching
    double decode_ms; // parallel band decode
    int bands;
    int mode;         // NJ_MODE_SINGLE: in one piece, _RST: at its restart markers, _SPLIT: speculative split, _PROG: progressive
    // speculative split only: for pieces 1..nsync, how far each thread had
    // to decode before it met the true decoding path (piece 0 starts right).
    // sync_mcus[i] = -1: never synchronised (the true path ran through it).
    int nsync;
    int32_t sync_mcus[256];   // "garbage" MCUs decoded before synchronising
    uint32_t sync_bits[256];  // distance of the sync point from the piece start
} nj_stats;

// Parses the headers. Returns 0 if the file is a JPEG we could read at all.
// cs: what a container says three components are (info->rgb, info->adobe follow):
#define NJ_CS_YCC 0        // nothing: Y Cb Cr (the JPEG default) unless the stream says R G B (Adobe's transform 0,
                           // or the ids R G B and no JFIF)
#define NJ_CS_RGB 1        // R G B unless the stream says Y Cb Cr (Adobe's transform 1, JFIF, the ids 1 2 3, chroma
                           // subsampled): DICOM's Photometric Interpretation RGB, which some files get wrong
#define NJ_CS_RGB_ADOBE 2  // R G B unless an Adobe marker says otherwise: PDF's DCTDecode /ColorTransform 0, which
                           // only that marker overrides
int nj_read_info(const uint8_t *data, size_t len, nj_info *info, int cs);

// Camera raw files (TIFF-based: Canon CR2, Nikon NEF, Sony ARW and others whose first
// image is a reduced one; Fujifilm RAF; Panasonic RW2): the big JPEG the camera stored beside the
// raw data (CR2: the first image; RAF: the one its header points to; RW2: its tag 0x2E, 1920
// pixels wide; others: the biggest JPEG of the directories and SubIFDs). Returns 0 and its byte range and the EXIF
// orientation (1..8) of the raw file (the JPEG itself has none; RAF: 0, its JPEG has
// its own EXIF). It is sRGB (also
// when the camera is set to Adobe RGB). data may be just the start of the file
// (for the header): the range can then run past len.
int nj_find_embedded(const uint8_t *data, size_t len, size_t *offset, size_t *size, int *orientation);

// Decodes into planar Y/Cb/Cr (no upsampling, no colour conversion: meant
// for a GPU shader; 4 components: C M Y K or Y Cb Cr K as stored, see adobe).
// planes[c] (ncomp of them) must hold plane_h[c] rows of pitch[c] bytes,
// pitch[c] >= plane_w[c]. nthreads: 1 on the calling thread, N on at most N threads (a
// progressive file on at most 4 of them: more can't be kept busy), <= 0 on all CPUs or as
// many as nj_set_max_workers says. Returns 0 on success.
// info: nj_read_info's result for the same data, which sizes the planes; the decoder parses the headers again and
// does not read it (a parse is well under a thousandth of a decode, 0.2 us).
int nj_decode_planes(const uint8_t *data, size_t len, const nj_info *info,
                     uint8_t *const planes[4], const size_t pitch[4],
                     int nthreads, nj_stats *stats);
// A 12-bit sequential (baseline / extended) JPEG (info->bits 12) the same way into planes of 16-bit
// samples 0 .. 4095: planes[c] holds plane_h[c] rows of pitch[c] bytes, pitch[c] >= 2 * plane_w[c].
// Its components as stored (Y Cb Cr, R G B or grey: the caller knows which). Returns 0 on success.
int nj_decode_planes16(const uint8_t *data, size_t len, const nj_info *info,
                       uint16_t *const planes[4], const size_t pitch[4],
                       int nthreads, nj_stats *stats);


// The number of worker threads of the calls that give no nthreads of their own (<= 0 there).
// 0 = all logical CPUs (progressive files: 4). The work is cut into many more pieces than
// threads (4 x logical CPUs for the marker scan), whatever the number of threads is.
void nj_set_max_workers(int n);
// Number of parallel tasks for restart-marker files, and bands of the
// reference engine (0: 2 x pieces).
void nj_set_bands(int n);
void nj_set_scalar_idct(int on);   // testing: plain C IDCT instead of AVX2 / NEON
void nj_set_chunks(int n);         // own engine: speculative chunks (0 = 32 x CPUs, fewer for a small file)
// The decoders keep their work buffers for the next image (they are as large as the largest image
// so far); this frees them.
void nj_free_buffers(void);

#ifdef NJ_REFERENCE
// ---- reference / comparison code, only when built with -DNJ_REFERENCE
// ---- (needs libjpeg-turbo). The viewer does not use any of it.

// Decodes into 32-bit BGRX (upsampled + converted on the CPU by libjpeg-turbo).
int nj_decode_bgrx(const uint8_t *data, size_t len, const nj_info *info,
                   uint8_t *dst, size_t pitch, int nthreads, nj_stats *stats);
// Planar engine: 0 (default) = own engine; 1 = old engine where libjpeg-turbo
// decodes the bands (Huffman decoded twice).
void nj_set_engine(int e);
// Old engine experiment: one sequential Huffman pass instead of speculation.
void nj_set_sequential_scan(int on);
#endif

#ifdef __cplusplus
}
#endif
