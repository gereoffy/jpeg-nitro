// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// nitroosm: OpenStreetMap XML (.osm: openstreetmap.org's export, JOSM's saves, Overpass answers; .osm.gz) and
// its binary format (.osm.pbf: Geofabrik's and BBBike's extracts, read whole into memory) for
// the viewers: a quick look at what a file holds, drawn as a map in OpenStreetMap Carto's colours,
// not a map application. Our own reader over libxml2: one page, the exported area (<bounds>), in
// metres on the ground with y down; land use, water, buildings (with their courtyards), roads and
// paths, administrative boundaries, and street and place names placed once at load (they grow with
// the zoom like the rest, and are left out while too small to read). Points of interest, public
// transport and what is under ground are not drawn.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nitroosm nitroosm;

// data: the .osm file, or it gzip'd (.osm.gz: unpacked as it is read, never whole), or a .osm.pbf. NULL if it is not
// OpenStreetMap data or nothing in it is drawn.
nitroosm *nitroosm_load(const void *data, size_t len);
void nitroosm_free(nitroosm *osm);
// The threads loading may read a .osm.pbf's blocks with (the viewers' -j; 0, the default: as many as the CPU's
// threads). Any thread.
void nitroosm_set_threads(int n);

int nitroosm_pages(const nitroosm *osm);   // 1 (0 for NULL)
// The background setting of the other drawings: kept, but a map is drawn on its own paper.
void nitroosm_set_background(nitroosm *osm, int background);
// Size of the page in metres: the exported area. Render coordinates start at its top left (north west).
void nitroosm_size(const nitroosm *osm, int page, double *w, double *h);
// Renders the page into a w x h BGRA buffer (premultiplied, opaque): pixel (i, j) shows the point
// (x0 + (i + 0.5) / scale, y0 + (j + 0.5) / scale) of the page. Returns 0 on success, 1 if cancelled
// (may be NULL; asked now and then while it renders) returned nonzero, -1 for bad arguments. Thread-safe:
// several renders of the same map may run at once.
int nitroosm_render(nitroosm *osm, int page, uint8_t *bgra, int w, int h, size_t pitch, double scale, double x0, double y0,
                    int (*cancelled)(void *ctx), void *ctx);

#ifdef __cplusplus
}
#endif
