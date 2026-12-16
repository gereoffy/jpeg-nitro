// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// nitro_view.h: the zoom / fit / pan arithmetic the four viewers share, the rules of a drawing's sharp
// detail, and their window title (header-only). Sizes are in device pixels: the image's as displayed (after its EXIF orientation),
// the view's. The viewers keep their own state (zoomed, scale, the image point at the view centre)
// and window handling; these are the rules all of them apply to it.
#pragma once
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

// An EXIF orientation as the viewers take it: 1..8, anything else (none, a platform decoder's 0) 1.
static inline int nv_orientation(int orientation) { return orientation >= 1 && orientation <= 8 ? orientation : 1; }

// An EXIF orientation (1..8) with the image turned by quarter turns clockwise after it (negative: counter-
// clockwise): the orientation that shows it so. The viewers' keys R / Shift+R turn the image on screen (a
// photo whose orientation is missing or wrong); nothing is written into the file.
static inline int nv_orientation_turn(int orientation, int quarter_turns) {
    static const unsigned char clockwise[9] = {6, 6, 7, 8, 5, 2, 3, 4, 1};   // (index 0: as 1)
    int o = nv_orientation(orientation);
    for (int n = quarter_turns & 3; n; n--) o = clockwise[o];
    return o;
}
// The point (cx, cy) of an image shown iw x ih, after the image is turned a quarter clockwise (delta 1) or
// counter-clockwise (-1): the centre of a zoomed-in view stays on the same detail.
static inline void nv_turn_point(double iw, double ih, int delta, double *cx, double *cy) {
    double x = *cx, y = *cy;
    if (delta > 0) *cx = ih - y, *cy = x;
    else *cx = y, *cy = iw - x;
}

// The image's size as displayed: EXIF orientations 5..8 turn it by 90 degrees.
static inline void nv_display_size(int w, int h, int orientation, double *iw, double *ih) {
    int swap = orientation >= 5;
    *iw = swap ? h : w;
    *ih = swap ? w : h;
}

// The scale that fits an image of iw x ih into a view of vw x vh; small images stay at 100%
// unless upscale (full screen, or key 0: fit to the screen).
static inline double nv_fit_scale(double iw, double ih, double vw, double vh, int upscale) {
    double s = vw / iw < vh / ih ? vw / iw : vh / ih;
    if (s > 1 && !upscale) s = 1;
    return s;
}

// The window content size for an image of w x h (in the units of the maximum mw x mh: pixels,
// or points on macOS): smaller than the screen: exactly 100% (unless upscale); larger: its
// aspect ratio, as large as fits. At least 320 x 200.
static inline void nv_content_size(double w, double h, double mw, double mh, int upscale, double *cw, double *ch) {
    double k = mw / w < mh / h ? mw / w : mh / h;
    if (!upscale && k > 1.0) k = 1.0;
    double x = k == 1 ? ceil(w) : floor(w * k), y = k == 1 ? ceil(h) : floor(h * k);
    *cw = x > 320 ? x : 320;
    *ch = y > 200 ? y : 200;
}

// The "fit" zoom used for snapping: that of the normal image-sized window (content cw x ch, in
// the image's units); the current window may have shrunk with a zoomed-out image.
static inline double nv_fit_snap_scale(double iw, double ih, double cw, double ch, int fit_screen) {
    double s = cw / iw < ch / ih ? cw / iw : ch / ih;
    return fit_screen || s < 1.0 ? s : 1.0;
}

// Keeps the view centre (cx, cy: an image point) inside the image at scale s, or centred
// where the image is smaller than the view.
static inline void nv_clamp_center(double iw, double ih, double vw, double vh, double s, double *cx, double *cy) {
    double w = vw / s, h = vh / s;
    if (iw <= w) *cx = iw / 2;
    else *cx = *cx < w / 2 ? w / 2 : *cx > iw - w / 2 ? iw - w / 2 : *cx;
    if (ih <= h) *cy = ih / 2;
    else *cy = *cy < h / 2 ? h / 2 : *cy > ih - h / 2 ? ih - h / 2 : *cy;
}

// The view centre after zooming from scale cur to ns around the anchor (ax, ay: device pixels
// from the view centre, y down): the image point under the anchor stays under it.
static inline void nv_zoom_anchor(double cur, double ns, double ax, double ay, double *cx, double *cy) {
    double px = *cx + ax / cur, py = *cy + ay / cur;   // image point under the anchor
    *cx = px - ax / ns;
    *cy = py - ay / ns;
}

// The scale after a zoom step by f from cur (fit: the snapping fit scale): a step crossing
// 100% or fit stops exactly there; between fit / 4 (or 25%) and 3200%; sqrt(2)^2 is exactly
// 200%; a step landing within 2% of fit is fit - except continuous steps (a touchpad's many
// small ones: the snap would swallow them).
static inline double nv_zoom_step(double cur, double fit, double f, int continuous) {
    double ns = cur * f;
    for (int k = 0; k < 2; k++) {
        double snap = k == 0 ? 1.0 : fit;
        if ((cur < snap - 1e-9 && ns > snap + 1e-9) || (cur > snap + 1e-9 && ns < snap - 1e-9)) {
            ns = snap;
            break;
        }
    }
    double lo = (fit < 1.0 ? fit : 1.0) / 4;
    if (ns > 32.0) ns = 32.0;
    if (ns < lo) ns = lo;
    double r = round(ns);
    if (r >= 1 && fabs(ns - r) < 1e-6 * r) ns = r;
    if (!continuous && fabs(ns - fit) < 0.02 * fit) ns = fit;
    return ns;
}

// Integer zoom of 200% or more draws a picture's pixels as exact blocks (the nearest pixel is sampled). Not a
// drawing's (a vector image): its pixels are not its own, it stays smooth until its sharp detail is there.
static inline int nv_nearest(double s, int drawing) { return s >= 2 && s == floor(s) && !drawing; }

// A drawing zoomed in beyond its decoded image gets a sharp detail: the visible part (nv_vector_detail_rect)
// rendered again at screen resolution on another thread, once the zoom and position have been still for
// NV_DETAIL_DELAY_MS, and drawn over the image. Until a new one is there, the last one is drawn where it belongs
// (scaled), so zooming stays smooth and only sharpens when it stops. One render at a time, stopped when another
// part is wanted meanwhile.
#define NV_DETAIL_DELAY_MS 80
// Whether a drawing shown at scale s (device pixels per decoded pixel) is to have one: the decoded image is not
// sharp enough.
static inline int nv_detail_wanted(double s) { return s > 1.001; }
// Whether the detail rendered at scale ds over the image's rectangle dx, dy, dw, dh (decoded pixels) still serves
// the view: a vw x vh view showing the image (iw x ih decoded pixels) at scale s, its top-left at device pixel
// (x0, y0). Its scale, and it covers the visible part (half a pixel spare); else a new one is wanted.
static inline int nv_detail_covers(double ds, double dx, double dy, double dw, double dh, double s, double x0, double y0,
                                   double iw, double ih, double vw, double vh) {
    double vl = x0 > 0 ? x0 : 0, vt = y0 > 0 ? y0 : 0;
    double vr = x0 + iw * s < vw ? x0 + iw * s : vw, vb = y0 + ih * s < vh ? y0 + ih * s : vh;
    return fabs(ds - s) <= 1e-9 * s && x0 + dx * s <= vl + 0.5 && y0 + dy * s <= vt + 0.5 && x0 + (dx + dw) * s >= vr - 0.5 &&
           y0 + (dy + dh) * s >= vb - 0.5;
}

// The window title of the current image: "name  50% (fit)  (3/12)  4000x3000  decode 12.3 ms", then what
// applies of a drawing's page and background, "[frame 2/9]", "[damaged]" and "+0.3 EV"; of an image not
// decoded "name  (3/12)  loading..." or "name  (3/12)  CANNOT DECODE: why"; the slideshow's state last.
typedef struct {
    const char *name;       // the file's name as shown (UTF-8)
    int index, count;       // its place in the list (from 0), the list's length
    int decoded;            // the image is decoded: scale ... ev3 below describe it; else ...
    int failed;             // ... it could not be (0: not yet, "loading...") ...
    const char *why;        // ... for this reason (NULL or "": none given)
    double scale;           // the zoom (1: 100%) ...
    int zoomed;             // ... 0: the image is fitted to the window
    int width, height;      // its size in pixels
    double decode_ms;
    const char *tail;       // a drawing's page and background (nv_vector_title_suffix), or NULL
    int frames, frame;      // a file of several frames: how many, the one shown (from 0)
    int damaged;            // cut off or damaged: what could be read is shown
    int ev3;                // the exposure correction in 1/3 EV (0: none, or an image that has none)
    double slide_ms;        // the slideshow's interval (0: no slideshow) ...
    int paused;             // ... and whether it is paused
} NvTitle;

static inline size_t nv_title_add(char *buf, size_t n, size_t k, const char *fmt, ...) {   // appends at k: the new length
    if (k + 1 >= n) return k;
    va_list ap;
    va_start(ap, fmt);
    int l = vsnprintf(buf + k, n - k, fmt, ap);
    va_end(ap);
    if (l < 0) buf[k] = 0;
    return l < 0 ? k : (size_t)l < n - k ? k + (size_t)l : n - 1;
}

// The title into buf (n bytes, UTF-8), returned; one too long is cut, at the end of a character.
static inline char *nv_title(char *buf, size_t n, const NvTitle *t) {
    size_t k = 0;
    if (!n) return buf;
    buf[0] = 0;
    if (t->decoded) {
        k = nv_title_add(buf, n, k, "%s  %.0f%%%s  (%d/%d)  %dx%d  decode %.1f ms", t->name, 100 * t->scale, t->zoomed ? "" : " (fit)",
                         t->index + 1, t->count, t->width, t->height, t->decode_ms);
        if (t->tail) k = nv_title_add(buf, n, k, "%s", t->tail);
        if (t->frames > 1) k = nv_title_add(buf, n, k, "  [frame %d/%d]", t->frame + 1, t->frames);
        if (t->damaged) k = nv_title_add(buf, n, k, "  [damaged]");
        if (t->ev3) k = nv_title_add(buf, n, k, "  %+.1f EV", t->ev3 / 3.0);
    } else if (t->failed) {
        k = nv_title_add(buf, n, k, "%s  (%d/%d)  CANNOT DECODE: %s", t->name, t->index + 1, t->count,
                         t->why && *t->why ? t->why : "unsupported or damaged");
    } else {
        k = nv_title_add(buf, n, k, "%s  (%d/%d)  loading...", t->name, t->index + 1, t->count);
    }
    if (t->slide_ms > 0 && t->paused) k = nv_title_add(buf, n, k, "   [slideshow paused: P]");
    else if (t->slide_ms > 0) k = nv_title_add(buf, n, k, "   [slideshow %g ms]", t->slide_ms);
    if (k + 1 >= n) {   // (full: the cut may be inside a character)
        size_t c = k;
        while (c > 0 && ((unsigned char)buf[c - 1] & 0xC0) == 0x80) c--;   // (its bytes after the first)
        unsigned char first = c > 0 ? (unsigned char)buf[c - 1] : 0;
        size_t len = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC0 ? 2 : 1;
        if (len > 1 && k - (c - 1) < len) buf[c - 1] = 0;
    }
    return buf;
}
