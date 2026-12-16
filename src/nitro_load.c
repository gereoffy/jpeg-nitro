// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitro_load: see nitro_load.h
#include "nitro_load.h"
#include "nitro_bytes.h"   // be16, be32, le32
#include "nitrodng.h"
#include "nitroheic.h"
#include "nitrojpeg.h"
#include "nitropng.h"
#include "nitropsd.h"
#include "nitrojpx.h"
#include "nitrojxl.h"
#include "nitrodicom.h"
#include "nitropcx.h"
#include "nitrotiff.h"
#include "nitrowebp.h"
#ifdef NV_DAV1D
#include "nitroavif.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <wchar.h>
#include <windows.h>
#endif

#define PAD 64   // zero bytes after the data read (the decoders may look a few bytes ahead)

// ---------------------------------------------------------------------------
// file names

const char *const nv_image_exts[] = {"jpg", "jpeg", "jpe", "jfif", "png", "heic", "heif", "avif", "webp", "tif", "tiff",
                                     "gif", "bmp", "psd", "psb", "cr2", "nef", "nrw", "arw", "raf", "rw2", "dng", "jp2", "j2k", "jpf", "jpx", "j2c", "jpc", "jph", "jhc", "jxl", "dcm", "dicom", "dic", "pcx", NULL};

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

// (an extension: the end of the path's last component after a dot, so one of two parts too, "osm.gz")
int nv_has_ext(const char *path, const char *const *exts) {
    const char *name = path;
    for (const char *c = path; *c; c++)
        if (*c == '/' || *c == '\\') name = c + 1;
    size_t n = strlen(name);
    for (int i = 0; exts[i]; i++) {
        size_t k = strlen(exts[i]);
        if (n < k + 1 || name[n - k - 1] != '.') continue;
        const char *a = name + n - k, *b = exts[i];
        while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) a++, b++;
        if (!*a && !*b) return 1;
    }
    return 0;
}

int nv_is_image_name(const char *path) { return nv_has_ext(path, nv_image_exts); }

#ifdef _WIN32
int nv_has_ext_w(const wchar_t *path, const char *const *exts) {
    const wchar_t *name = path;
    for (const wchar_t *c = path; *c; c++)
        if (*c == L'/' || *c == L'\\') name = c + 1;
    size_t n = wcslen(name);
    for (int i = 0; exts[i]; i++) {
        size_t k = strlen(exts[i]);
        if (n < k + 1 || name[n - k - 1] != L'.') continue;
        const wchar_t *a = name + n - k;
        const char *b = exts[i];
        while (*a && *b && *a < 128 && lower((int)*a) == (int)*b) a++, b++;
        if (!*a && !*b) return 1;
    }
    return 0;
}

int nv_is_image_name_w(const wchar_t *path) { return nv_has_ext_w(path, nv_image_exts); }
#endif

char *nv_ext_list(char *buf, size_t n, const char *prefix, const char *sep) {
    size_t o = 0;
    buf[0] = 0;
    for (int i = 0; nv_image_exts[i] && o < n; i++)
        o += (size_t)snprintf(buf + o, n - o, "%s%s%s", i ? sep : "", prefix, nv_image_exts[i]);
    buf[n - 1] = 0;
    return buf;
}

// ---------------------------------------------------------------------------
// reading

static FILE *open_rb(const char *path) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n);
    FILE *f = _wfopen(w, L"rb");
    free(w);
    return f;
#else
    return fopen(path, "rb");
#endif
}

static int seek_to(FILE *f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (long long)off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

static int64_t file_size(FILE *f) {
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END)) return -1;
    int64_t n = _ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END)) return -1;
    int64_t n = (int64_t)ftello(f);
#endif
    return seek_to(f, 0) ? -1 : n;
}

static int read_all(FILE *f, void *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        size_t r = fread((uint8_t *)buf + got, 1, n - got, f);
        if (!r) return -1;
        got += r;
    }
    return 0;
}

static int pread_all(FILE *f, void *buf, size_t n, uint64_t off) {
    if (seek_to(f, off)) return -1;
    return read_all(f, buf, n);
}

// The header of a camera raw file's own JPEG (at eoff of the n bytes at b; beyond them read from f, if not NULL):
// 0 if it is one.
static int embedded_info(FILE *f, const uint8_t *b, size_t n, size_t eoff, nj_info *ji) {
    uint8_t *jb = NULL;
    const uint8_t *jp = b + eoff;
    size_t jn = eoff < n ? n - eoff : 0;
    if (jn < 65536 && f) {   // the JPEG's header lies beyond what was read: read it
        jb = malloc(65536 + PAD);
        if (!jb) return -1;
        jn = pread_all(f, jb, 65536, eoff) ? 0 : 65536;
        memset(jb + jn, 0, PAD);
        jp = jb;
    }
    int r = jn ? nj_read_info(jp, jn, ji, NJ_CS_YCC) : -1;
    free(jb);
    return r;
}

// Whether a file's raw image is developed (nitrodng: a DNG, RW2 or ARW; *di its info): not an ARW whose own JPEG
// is nearly as large (the newer Sonys store a full-size one: quicker, and the camera's look). f as above.
static int develop_raw(FILE *f, const uint8_t *b, size_t n, ndng_info *di) {
    if (ndng_read_info(b, n, di)) return 0;
    if (di->kind != NDNG_ARW) return 1;
    size_t eoff, esize;
    int o;
    nj_info ji;
    if (nj_find_embedded(b, n, &eoff, &esize, &o) || embedded_info(f, b, n, eoff, &ji)) return 1;
    int jl = ji.width > ji.height ? ji.width : ji.height, rl = di->width > di->height ? di->width : di->height;
    return (int64_t)jl * 10 < (int64_t)rl * 9;   // (its long side less than 90 %: a 1616 x 1080 one)
}

uint8_t *nv_read_file(const char *path, size_t *len) {
    FILE *f = open_rb(path);
    if (!f) return NULL;
    int64_t sz = file_size(f);
    uint8_t *d = NULL;
    if (sz > 0 && (uint64_t)sz < ((uint64_t)1 << 40) && (d = malloc((size_t)sz + PAD))) {
        if (read_all(f, d, (size_t)sz)) {
            free(d);
            d = NULL;
        } else {
            memset(d + sz, 0, PAD);
            *len = (size_t)sz;
        }
    }
    fclose(f);
    return d;
}

// PSD / PSB: only what the merged image needs (most of a big PSD is layer data). A slim PSD in
// memory: header + colour mode data + image resources (ICC profile) + an empty layer section
// that keeps the layer count's sign (merged transparency) + the merged image data; the 64-byte
// padding after it. NULL if the file is not a sane PSD (the caller reads it all).
static uint8_t *read_psd_merged(const char *path, size_t *len) {
    FILE *f = open_rb(path);
    if (!f) return NULL;
    uint8_t *out = NULL, h[26], b[8];
    int64_t sz = file_size(f);
    if (sz <= 0 || pread_all(f, h, 26, 0) || memcmp(h, "8BPS", 4)) goto done;
    {
        uint64_t size = (uint64_t)sz, pos = 26;
        int psb = h[5] == 2;
        size_t L = psb ? 8 : 4;
        for (int k = 0; k < 2; k++) {   // colour mode data, image resources
            if (pread_all(f, b, 4, pos)) goto done;
            pos += 4 + (uint64_t)be32(b);
            if (pos > size) goto done;
        }
        uint64_t head = pos, lm = 0;   // bytes kept as they are
        if (pread_all(f, b, L, pos)) goto done;
        for (size_t i = 0; i < L; i++) lm = lm << 8 | b[i];
        uint64_t x = pos + L + lm;   // merged image data (compression field first)
        if (lm > size || x + 2 > size) goto done;
        int16_t count = 0;
        if (lm >= L + 2) {
            uint8_t c[10];
            if (pread_all(f, c, L + 2, pos + L)) goto done;
            uint64_t li = 0;
            for (size_t i = 0; i < L; i++) li = li << 8 | c[i];
            if (li >= 2) count = (int16_t)be16(c + L);
        }
        uint64_t merged = size - x, total = head + L + L + 2 + merged;
        out = malloc((size_t)total + PAD);
        if (!out) goto done;
        if (pread_all(f, out, (size_t)head, 0)) { free(out); out = NULL; goto done; }
        uint8_t *q = out + head;
        uint64_t slim = L + 2;   // layer and mask section: layer info (length 2) + layer count
        for (size_t i = 0; i < L; i++) q[i] = (uint8_t)(slim >> (8 * (L - 1 - i)));
        for (size_t i = 0; i < L; i++) q[L + i] = (uint8_t)(2 >> (8 * (L - 1 - i)));
        q[2 * L] = (uint8_t)((uint16_t)count >> 8);
        q[2 * L + 1] = (uint8_t)count;
        if (pread_all(f, q + 2 * L + 2, (size_t)merged, x)) { free(out); out = NULL; goto done; }
        memset(out + total, 0, PAD);
        *len = (size_t)total;
    }
done:
    fclose(f);
    return out;
}

// Camera raw files by their extension (CR2, NEF, NRW, ARW, RAF): reads only the start (the TIFF
// directories) and the full-size JPEG nitrojpeg finds there, not the raw data (most of the 10-30
// MB); with the 64-byte padding. *orientation: the raw file's (0: the JPEG's own, RAF). NULL if
// it is not such a file, there is no such JPEG, or nitrodng develops its raw image (an ARW whose JPEG is
// only 1616 x 1080): the caller reads it all.
static uint8_t *read_raw_jpeg(const char *path, size_t *len, int *orientation) {
    static const char *const e[] = {"cr2", "nef", "nrw", "arw", "raf", NULL};
    if (!nv_has_ext(path, e)) return NULL;
    FILE *f = open_rb(path);
    if (!f) return NULL;
    uint8_t *out = NULL;
    int64_t sz = file_size(f);
    size_t cap = 1 << 20;   // (Nikon puts the SubIFD directories after the maker notes: ~270 KB in)
    uint8_t *hdr = malloc(cap + PAD);
    size_t n = hdr ? fread(hdr, 1, cap, f) : 0, off, size;
    if (hdr) memset(hdr + n, 0, PAD);
    ndng_info di;   // (an ARW with a small JPEG: nitrodng develops it, the whole file is read)
    if (n > 0 && sz > 0 && !develop_raw(f, hdr, n, &di) && !nj_find_embedded(hdr, n, &off, &size, orientation) && off < (uint64_t)sz &&
        size <= (uint64_t)sz - off && size < ((size_t)1 << 31) && (out = malloc(size + PAD))) {
        if (!pread_all(f, out, size, off)) {
            memset(out + size, 0, PAD);
            *len = size;
        } else {
            free(out);
            out = NULL;
        }
    }
    free(hdr);
    fclose(f);
    return out;
}

uint8_t *nv_read_image(const char *path, size_t *len, int max_tex, int *raw_orientation, int *raw_read) {
    static const char *const psd[] = {"psd", "psb", NULL};
    uint8_t *data = NULL;
    *raw_orientation = 0;
    *raw_read = 0;
    if (nv_has_ext(path, psd)) {
        data = read_psd_merged(path, len);
        ps_info pi;   // only if nitropsd can decode it: the platform's decoder gets the whole file
        if (data && (ps_read_info(data, *len, &pi) || !pi.supported || pi.width > max_tex || pi.height > max_tex)) {
            free(data);
            data = NULL;
        }
    }
    int orient = 0;   // a camera raw (CR2, NEF ...) shows its full-size JPEG (nitrojpeg finds it): only that is read
                      // (an ARW with a small one: the whole file, developed by nitrodng)
    if (!data && (data = read_raw_jpeg(path, len, &orient))) {
        *raw_orientation = orient;   // (0: the JPEG's own, RAF)
        *raw_read = 1;
    }
    if (!data) data = nv_read_file(path, len);
    return data;
}

// ---------------------------------------------------------------------------
// decoding

const char *nv_mode_name(int mode) {
    switch (mode) {
    case NJ_MODE_PROG: return "prog";
    case NJ_MODE_SPLIT: return "split";
    case NJ_MODE_RST: return "RST";
    case NJ_MODE_SINGLE: return "single";
    case NV_MODE_NITROPNG: return "nitropng";
    case NV_MODE_NITROPSD: return "nitropsd";
    case NV_MODE_SVG: return "svg";
    case NV_MODE_CDR: return "cdr";
    case NV_MODE_DXF: return "dxf";
    case NV_MODE_VISIO: return "visio";
    case NV_MODE_META: return "metafile";
    case NV_MODE_DRAWIO: return "drawio";
    case NV_MODE_OSM: return "osm";
    case NV_MODE_PDF: return "pdf";
    case NV_MODE_FONT: return "font";
    case NV_MODE_DJVU: return "djvu";
    case NV_MODE_NITROHEIC: return "nitroheic";
    case NV_MODE_NITRODNG: return "nitrodng";
    case NV_MODE_NITROWEBP: return "nitrowebp";
    case NV_MODE_NITROTIFF: return "nitrotiff";
    case NV_MODE_NITROJPX: return "nitrojpx";
    case NV_MODE_NITRODICOM: return "nitrodicom";
    case NV_MODE_NITROJXL: return "nitrojxl";
    case NV_MODE_NITROPCX: return "nitropcx";
    case NV_MODE_NITROAVIF: return "nitroavif";
    default: return NULL;
    }
}

static size_t align_up(size_t v, size_t a) { return (v + a - 1) / a * a; }

// planes of pw x ph at aligned pitches, one after the other: the offsets; returns the total size
static size_t plane_layout(NvImage *img, int n, const int *pw, const int *ph, size_t align) {
    size_t total = 0;
    for (int c = 0; c < n; c++) {
        img->pitch[c] = align_up((size_t)pw[c], align);
        img->offset[c] = total;
        total = align_up(total + img->pitch[c] * (size_t)ph[c], align);
        img->pw[c] = pw[c];
        img->ph[c] = ph[c];
    }
    return total;
}

// a buffer for planes of pw x ph in plane_layout's layout (*total: its size), planes[] pointing at them
static uint8_t *yuv_buffer(const NvDecoder *dec, NvImage *img, int n, const int *pw, const int *ph, size_t *cap, size_t *total,
                           uint8_t *planes[3]) {
    *total = plane_layout(img, n, pw, ph, dec->align);
    uint8_t *b = dec->get(*total, cap, dec->ctx);
    for (int c = 0; b && c < 3; c++) planes[c] = b + img->offset[c];
    return b;
}

// a buffer for a BGRA image of w x h (img describes it), with extra bytes after the pixels
static uint8_t *bgra_buffer(const NvDecoder *dec, NvImage *img, int w, int h, size_t extra, size_t *cap) {
    size_t pitch = align_up((size_t)w * 4, dec->align);
    uint8_t *buf = dec->get(pitch * (size_t)h + extra, cap, dec->ctx);
    if (!buf) return NULL;
    img->kind = NV_BGRA;
    img->width = w;
    img->height = h;
    img->pitch[0] = pitch;
    img->size = pitch * (size_t)h;
    img->bands = 1;
    return buf;
}

// 4:2:0 planes (HEIC, WebP) of w x h in a buffer of plane_layout's layout
static void yuv420(NvImage *img, int w, int h, size_t total) {
    img->kind = NV_YUV;
    img->width = w;
    img->height = h;
    img->ncomp = 3;
    img->h[0] = img->v[0] = 2;
    img->h[1] = img->h[2] = img->v[1] = img->v[2] = 1;
    img->hmax = img->vmax = 2;
    img->size = total;
}

#define GIVE_BACK(b) do { if (b) dec->put(b, *cap, dec->ctx); else oom = 1; b = NULL; } while (0)

int nv_decode(uint8_t *data, size_t *len, int raw_orientation, int raw_read, const NvDecoder *dec, NvImage *img,
              uint8_t **buf, size_t *cap) {
    size_t n = *len, total;
    int oom = 0, mt = dec->max_tex, orient = 0;
    uint8_t *b = NULL;
    memset(img, 0, sizeof *img);
    img->orientation = 1;
    *buf = NULL;
    *cap = 0;
    npcx_info pcx;   // a PCX (below)
    ndng_info di;   // a DNG / RW2 / ARW: its raw image developed by nitrodng (else its largest JPEG below)
    if (!raw_read && develop_raw(NULL, data, n, &di)) {
        if ((di.width > mt || di.height > mt) && di.width / 2 <= mt && di.height / 2 <= mt) ndng_half(&di);   // (an S1R's 187 MP)
        if (di.width <= mt && di.height <= mt) {
            b = bgra_buffer(dec, img, di.width, di.height, 0, cap);
            img->ev3 = dec->dng_ev3;
            di.ev = img->ev3 / 3.0f;
            int bands = 1;
            int r = b ? ndng_decode(data, n, &di, b, img->pitch[0], dec->threads, &bands) : -1;
            if (r >= 0) {
                img->damaged = r;
                img->bands = bands;
                img->orientation = di.orientation;
                img->mode = NV_MODE_NITRODNG;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
        }
        img->error = "DNG decode failed";
    }
    // (a DICOM file may be a TIFF file too, its header in the preamble: it is read as DICOM, which says how to show it)
    int dicom = n >= 132 && !memcmp(data + 128, "DICM", 4);
    size_t eoff, esize;
    if (!raw_read && !dicom && !nj_find_embedded(data, n, &eoff, &esize, &orient) && eoff < n && esize <= n - eoff) {
        memmove(data, data + eoff, esize);   // (a raw file with another extension: read whole)
        memset(data + esize, 0, PAD);        // (the zero padding nv_read_file leaves after the data)
        n = *len = esize;
        raw_orientation = orient;
    }
    if (n >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8)) {
        np_info pi;   // nitropng: 8-bit gray / gray+alpha / RGB / RGBA, non-interlaced: the rows as they are
        if (np_read_info(data, n, &pi) || !pi.convertible) {
            img->error = "Unsupported PNG (interlaced)";
        } else if (pi.width > mt || pi.height > mt) {
            img->orientation = pi.orientation;
            img->error = "Unsupported PNG (too large)";
        } else if (pi.supported) {
            img->orientation = pi.orientation;   // (eXIf chunk)
            b = dec->get(pi.raw_size, cap, dec->ctx);
            np_stats ps;
            if (b && !np_decode(data, n, &pi, b, dec->threads, &ps)) {
                img->kind = NV_PNG;
                img->width = pi.width;
                img->height = pi.height;
                img->ncomp = pi.channels;
                img->pitch[0] = pi.stride + 1;   // rows keep their filter-type byte
                img->size = pi.raw_size;
                img->bands = ps.chunks;
                img->mode = NV_MODE_NITROPNG;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            img->error = "PNG decode failed";
        } else {   // palette, 1 / 2 / 4 / 16-bit, a transparency key: the rows decoded, then made BGRX (in parallel)
            img->orientation = pi.orientation;
            size_t rcap = 0;
            uint8_t *raw = dec->get(pi.raw_size, &rcap, dec->ctx);
            b = raw ? bgra_buffer(dec, img, pi.width, pi.height, 0, cap) : NULL;
            np_stats ps;
            if (b && !np_decode(data, n, &pi, raw, dec->threads, &ps) &&
                !np_to_bgrx(data, n, &pi, raw, b, img->pitch[0], dec->threads)) {
                dec->put(raw, rcap, dec->ctx);
                img->bands = ps.chunks;
                img->mode = NV_MODE_NITROPNG;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            if (raw) dec->put(raw, rcap, dec->ctx);
            else oom = 1;
            img->error = "PNG decode failed";
        }
    } else if (n >= 4 && !memcmp(data, "8BPS", 4)) {
        ps_info pi;   // nitropsd: merged image of 8-bit RGB / grayscale PSD and PSB
        if (ps_read_info(data, n, &pi) || !pi.supported) {
            img->error = "Unsupported PSD/PSB";
        } else if (pi.width > mt || pi.height > mt) {
            img->error = "Unsupported PSD/PSB (too large)";
        } else {
            size_t P = (size_t)(pi.ncolor + pi.alpha);
            b = dec->get(pi.plane_size * P, cap, dec->ctx);
            ps_stats ps;
            int r = b ? ps_decode(data, n, &pi, b, dec->threads, &ps) : -1;
            if (r >= 0) {
                img->damaged = r;   // (a damaged row's rest, the rows cut off: black)
                img->kind = NV_PLANAR;
                img->width = pi.width;
                img->height = pi.height;
                img->ncomp = pi.ncolor;
                img->hasa = pi.alpha;
                img->pitch[0] = (size_t)pi.width;
                for (int c = 0; c < 3; c++) img->offset[c] = pi.ncolor == 3 ? c * pi.plane_size : 0;
                img->size = pi.plane_size * P;
                img->bands = 1;
                img->mode = NV_MODE_NITROPSD;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            img->error = "PSD decode failed";
        }
    } else if (n >= 3 && data[0] == 0xFF && data[1] == 0xD8) {
        nj_info fi;
        int ok = !nj_read_info(data, n, &fi, NJ_CS_YCC);
        img->orientation = raw_orientation ? raw_orientation : ok ? fi.orientation : 1;   // (for the fallback too)
        if (!ok || !fi.supported || fi.ncomp == 4) {   // (CMYK / YCCK: the platform's decoder, with its profile)
            img->error = "Unsupported JPEG";
        } else if (fi.width > mt || fi.height > mt) {
            img->error = "Unsupported JPEG (too large)";
        } else {
            uint8_t *planes[3];
            b = yuv_buffer(dec, img, fi.ncomp, fi.plane_w, fi.plane_h, cap, &total, planes);
            nj_stats st;
            if (b) {
                if (!nj_decode_planes(data, n, &fi, planes, img->pitch, dec->threads, &st)) {
                    img->kind = NV_YUV;
                    img->width = fi.width;
                    img->height = fi.height;
                    img->ncomp = fi.ncomp;
                    for (int c = 0; c < 3; c++) {
                        img->h[c] = c < fi.ncomp ? fi.h[c] : 1;
                        img->v[c] = c < fi.ncomp ? fi.v[c] : 1;
                    }
                    img->hmax = fi.hmax;
                    img->vmax = fi.vmax;
                    img->size = total;
                    img->mode = st.mode;
                    img->bands = st.bands;
                    *buf = b;
                    return 0;
                }
            }
            GIVE_BACK(b);
            img->error = "JPEG decode failed";
        }
    } else if (n >= 12 && !memcmp(data + 4, "ftyp", 4)) {
        nh_info hi;   // HEIC: its HEVC tiles decoded in parallel (nitroheic: nitrohevc if built with it,
                      // make NITROHEVC=1; else VideoToolbox on macOS)
        static const char *const avif[] = {"avif", "avis", NULL};
        if (nh_read_info(data, n, &hi)) {   // (not a HEIC nitroheic reads: named by what the file says it is)
            img->error = nh_has_brand(data, n, avif) ? "Unsupported AVIF" : "Unsupported HEIC";
        } else if (!nh_decoder()) {
            img->error = "HEIC: no HEVC decoder in this build (make NITROHEVC=1)";   // (the system's then)
        } else if (hi.plane_w[0] > mt || hi.plane_h[0] > mt) {
            img->error = "Unsupported HEIC (too large)";
        } else {
            uint8_t *planes[3];
            b = yuv_buffer(dec, img, 3, hi.plane_w, hi.plane_h, cap, &total, planes);
            if (b) {
                if (!nh_decode_planes(data, n, &hi, planes, img->pitch, dec->threads)) {
                    yuv420(img, hi.width, hi.height, total);   // (full range BT.601 4:2:0, as a JPEG)
                    img->orientation = hi.orientation;
                    img->icc = hi.icc;
                    img->icc_len = hi.icc_len;
                    img->mode = NV_MODE_NITROHEIC;
                    img->bands = hi.ntiles;
                    *buf = b;
                    return 0;
                }
            }
            GIVE_BACK(b);
            img->error = "HEIC decode failed";
        }
#ifdef NV_DAV1D
        na_info ai;   // AVIF: AV1 through dav1d, our colour conversion (in parallel)
        if (na_read_info(data, n, &ai)) {
            // (not an AVIF nitroavif reads: the HEIC branch's message stands)
        } else if (ai.width > mt || ai.height > mt) {
            img->error = "Unsupported AVIF (too large)";
        } else {
            b = bgra_buffer(dec, img, ai.width, ai.height, 0, cap);
            if (b && !na_decode(data, n, &ai, b, img->pitch[0], dec->threads)) {
                img->orientation = ai.orientation;
                img->icc = ai.icc;
                img->icc_len = ai.icc_len;
                img->mode = NV_MODE_NITROAVIF;
                img->bands = ai.ntiles;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            img->error = "AVIF decode failed";
        }
#endif
    } else if (n >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4)) {
        nw_info wi;   // lossy WebP: nitrowebp (the tokens parsed on one thread, the rows reconstructed on another)
        if (nw_read_info(data, n, &wi)) {
            img->error = "Unsupported WebP (lossless, alpha, animation)";
        } else if (wi.plane_w[0] > mt || wi.plane_h[0] > mt) {
            img->error = "Unsupported WebP (too large)";
        } else {
            uint8_t *planes[3];
            b = yuv_buffer(dec, img, 3, wi.plane_w, wi.plane_h, cap, &total, planes);
            if (b) {
                if (!nw_decode_planes(data, n, &wi, planes, img->pitch, dec->threads)) {
                    yuv420(img, wi.width, wi.height, total);   // (limited range BT.601 4:2:0)
                    img->limited = 1;
                    img->orientation = wi.orientation;
                    img->icc = wi.icc;
                    img->icc_len = wi.icc_len;
                    img->mode = NV_MODE_NITROWEBP;
                    img->bands = 1;
                    *buf = b;
                    return 0;
                }
            }
            GIVE_BACK(b);
            img->error = "WebP decode failed";
        }
    } else if (!dicom && n >= 8 && data[0] == data[1] && (data[0] == 'I' || data[0] == 'M')) {
        nt_info ti;   // TIFF: nitrotiff (strips / tiles in parallel; uncompressed: straight from the file); the page asked for
        int r = nt_read_info(data, n, &ti, dec->frame);
        img->frames = ti.pages > 1 ? ti.pages : 0;   // (also when this page is not ours: the others can be turned to)
        img->frame = ti.page;
        if (r) {
            img->error = "Unsupported TIFF (JPEG, YCbCr, floating point ...)";
        } else if (ti.width > mt || ti.height > mt) {
            img->error = "Unsupported TIFF (too large)";
        } else {
            b = bgra_buffer(dec, img, ti.width, ti.height, 0, cap);
            if (b && !nt_decode(data, n, &ti, b, img->pitch[0], dec->threads)) {
                img->orientation = ti.orientation;
                img->icc = ti.photometric == 2 ? ti.icc : NULL;   // (scanners: Adobe RGB ...)
                img->icc_len = ti.icc_len;
                img->mode = NV_MODE_NITROTIFF;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            img->error = "TIFF decode failed";
        }
    } else if ((n >= 12 && !memcmp(data, "\0\0\0\x0cjP  \r\n\x87\n", 12)) || (n >= 4 && !memcmp(data, "\xff\x4f\xff\x51", 4))) {
        // JPEG 2000 (a JP2 file or a raw codestream): nitrojpx (code-blocks, wavelets, tiles in parallel).
        // One beyond max_tex at half, a quarter ... of its size: its finest resolution levels left out.
        int jw = 0, jh = 0, r = 0;
        njpx_image ji;
        if (njpx_size(data, n, &jw, &jh)) {
            img->error = "Unsupported JPEG 2000";
        } else {
            while (r < 7 && (((jw - 1) >> r) + 1 > mt || ((jh - 1) >> r) + 1 > mt)) r++;
            if (njpx_decode(data, n, NJPX_IMAGE | (r ? NJPX_REDUCE(r) : 0) | (dec->threads == 1 ? NJPX_SINGLE_THREAD : 0), &ji)) {
                img->error = "Unsupported JPEG 2000 (Part 2, HTJ2K, too large ...)";
            } else {
                if (ji.width > mt || ji.height > mt) {
                    img->error = "Unsupported JPEG 2000 (too large)";
                } else {
                    b = bgra_buffer(dec, img, ji.width, ji.height, 0, cap);
                    if (b && !njpx_bgra(&ji, b, img->pitch[0])) {
                        img->orientation = 1;
                        img->icc = ji.ncomp - (ji.alpha >= 0) == 3 ? ji.icc : NULL;
                        img->icc_len = ji.icc_len;
                        img->mode = NV_MODE_NITROJPX;
                        img->damaged = ji.damaged;
                        njpx_free(&ji);
                        *buf = b;
                        return 0;
                    }
                    GIVE_BACK(b);
                    img->error = "Unsupported JPEG 2000 (CMYK ...)";
                }
                njpx_free(&ji);
            }
        }
    } else if ((n >= 12 && !memcmp(data, "\0\0\0\x0cJXL \r\n\x87\n", 12)) || (n >= 2 && data[0] == 0xff && data[1] == 0x0a)) {
        // JPEG XL: nitrojxl (groups in parallel). The ICC profile its pixels are in goes after them in the buffer.
        njxl_info xi;
        if (njxl_info_read(data, n, &xi)) {
            img->error = "Unsupported JPEG XL";
        } else if (xi.width > mt || xi.height > mt) {
            img->error = "Unsupported JPEG XL (too large)";
        } else {
            b = bgra_buffer(dec, img, xi.width, xi.height, xi.icc_len, cap);   // (the profile goes after the pixels)
            njxl_info di;
            if (b && !njxl_decode(data, n, dec->threads == 1 ? NJXL_SINGLE_THREAD : 0, NJXL_BGRA8, b, img->pitch[0], &di)) {
                img->damaged = di.damaged;
                njxl_info_free(&di);
                img->orientation = xi.orientation;
                if (xi.icc) {
                    memcpy(b + img->size, xi.icc, xi.icc_len);
                    img->icc = b + img->size;
                    img->icc_len = xi.icc_len;
                }
                img->mode = NV_MODE_NITROJXL;
                njxl_info_free(&xi);
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            img->error = "Unsupported JPEG XL (patches, splines, layers ...)";
        }
        njxl_info_free(&xi);
    } else if (n >= 128 && data[0] == 0x0a && !npcx_read_info(data, n, &pcx)) {
        // PCX: nitropcx (the run-length data walked once for where its bands of rows start, then they are decoded in parallel)
        if (pcx.width > mt || pcx.height > mt) {
            img->error = "Unsupported PCX (too large)";
        } else {
            b = bgra_buffer(dec, img, pcx.width, pcx.height, 0, cap);
            int bands = 1;
            int r = b ? npcx_decode(data, n, &pcx, b, img->pitch[0], dec->threads, &bands) : -1;
            if (r >= 0) {
                img->damaged = r;   // (cut off: the rows it does not reach black)
                img->bands = bands;
                img->mode = NV_MODE_NITROPCX;
                *buf = b;
                return 0;
            }
            GIVE_BACK(b);
            img->error = "PCX decode failed";
        }
    } else {
        ndcm_info ci;   // DICOM: nitrodicom (the frame asked for; grey shades by the exposure correction, as a DNG)
        if (!ndcm_read_info(data, n, &ci)) {
            if (ci.error) {
                img->error = ci.error;
            } else if (ci.width > mt || ci.height > mt) {
                img->error = "Unsupported DICOM (too large)";
            } else {
                b = bgra_buffer(dec, img, ci.width, ci.height, 0, cap);
                img->ev3 = dec->dng_ev3;
                ci.ev = img->ev3 / 3.0f;
                img->frames = ci.frames > 1 ? ci.frames : 0;
                img->frame = nv_frame_for(dec->frame, ci.frames);
                if (b && !ndcm_decode(data, n, &ci, img->frame, b, img->pitch[0], dec->threads)) {
                    img->mode = NV_MODE_NITRODICOM;
                    *buf = b;
                    return 0;
                }
                GIVE_BACK(b);
                img->error = "DICOM decode failed";
            }
        }
    }
    return oom ? -1 : 1;
}

// ---------------------------------------------------------------------------
// the size from the header

int nv_image_size_from_file(const char *path, double *w, double *h) {
    FILE *f = open_rb(path);
    if (!f) return 0;
    uint8_t *b = malloc((1 << 20) + PAD);   // (camera raw: Nikon's SubIFD directories are ~270 KB in)
    if (!b) {
        fclose(f);
        return 0;
    }
    size_t n = fread(b, 1, 1 << 20, f);
    memset(b + n, 0, PAD);
    ndng_info di;   // a DNG / RW2 / ARW: its developed raw image
    nw_info wi;     // WebP (its VP8 chunk may go on beyond what was read)
    nj_info ji;
    np_info pi;
    size_t eoff, esize;
    int raw_orientation, ok = 0, o = 1;
    if (develop_raw(f, b, n, &di)) {
        *w = di.width; *h = di.height; o = di.orientation; ok = 1;
    } else if (!nw_read_info(b, n, &wi)) {
        *w = wi.width; *h = wi.height; o = wi.orientation; ok = 1;
    } else if (!nj_find_embedded(b, n, &eoff, &esize, &raw_orientation)) {   // camera raw (CR2, NEF ...): its JPEG's header
        if (!embedded_info(f, b, n, eoff, &ji)) {
            *w = ji.width; *h = ji.height; o = raw_orientation ? raw_orientation : ji.orientation; ok = 1;   // (RAF: the JPEG's own)
        }
    }
    if (!ok && n >= 8 && b[0] == b[1] && (b[0] == 'I' || b[0] == 'M')) {   // TIFF: from its directory (Photoshop's is at the end)
        int le = b[0] == 'I', tw, th, to;
        uint32_t dir = le ? le32(b + 4) : be32(b + 4);
        uint8_t db[65536];
        size_t got = 0;
        if (dir + 2 <= n) {
            got = n - dir < sizeof db ? n - dir : sizeof db;
            memcpy(db, b + dir, got);
        } else if (!seek_to(f, dir)) {
            got = fread(db, 1, sizeof db, f);
        }
        if (!nt_dir_size(db, got, le, &tw, &th, &to)) {
            *w = tw; *h = th; o = to; ok = 1;
        }
    }
    if (!ok && n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && !nj_read_info(b, n, &ji, NJ_CS_YCC)) {
        *w = ji.width; *h = ji.height; o = ji.orientation; ok = 1;
    }
    if (!ok) {   // JPEG 2000
        int jw, jh;
        if (!njpx_size(b, n, &jw, &jh)) {
            *w = jw; *h = jh; ok = 1;
        }
    }
    if (!ok) {   // JPEG XL
        int jw, jh, jo;
        if (!njxl_size(b, n, &jw, &jh, &jo)) {
            *w = jw; *h = jh; o = jo; ok = 1;
        }
    }
    if (!ok && !np_read_info(b, n, &pi)) {   // (an eXIf after the first MB: not seen here)
        *w = pi.width; *h = pi.height; o = pi.orientation; ok = 1;
    }
    if (!ok && n >= 128 && b[0] == 0x0a) {   // PCX (its header)
        npcx_info pcx;
        if (!npcx_read_info(b, n, &pcx)) {
            *w = pcx.width; *h = pcx.height; ok = 1;
        }
    }
    if (!ok) {   // DICOM (the header before its pixel data)
        ndcm_info ci;
        if (!ndcm_read_info(b, n, &ci) && ci.width > 0 && ci.height > 0) {
            *w = ci.width; *h = ci.height; ok = 1;
        }
    }
    if (!ok && n >= 26 && !memcmp(b, "8BPS", 4)) {   // (ps_read_info wants the whole file)
        *h = (double)be32(b + 14);
        *w = (double)be32(b + 18);
        ok = *w > 0 && *h > 0;
    }
    free(b);
    fclose(f);
    if (ok && o >= 5) { double t = *w; *w = *h; *h = t; }
    return ok;
}
