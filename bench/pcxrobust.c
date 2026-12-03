// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// Damaged PCX files under ASan + UBSan: truncations and byte / bit mutations (the header, the run-length
// data, the VGA palette at the end). Each case is decoded on one thread and in parallel, and the two
// pictures must be the same (the bands' start found by the first pass):
//   make bench/pcxrobust && bench/pcxrobust files.pcx ...
#include "../src/nitropcx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static size_t cases, decoded, damaged;
static void run(const uint8_t *d, size_t n) {
    npcx_info info;
    if (npcx_read_info(d, n, &info)) return;
    size_t px = (size_t)info.width * info.height, pitch = (size_t)info.width * 4;
    if (px > ((size_t)1 << 22)) return;   // (keeps the run short)
    uint8_t *one = malloc(px * 4), *par = malloc(px * 4);
    if (!one || !par) abort();
    int r1 = npcx_decode(d, n, &info, one, pitch, 1, NULL), r2 = npcx_decode(d, n, &info, par, pitch, 0, NULL);
    cases++;
    if (r1 < 0 || r1 != r2 || memcmp(one, par, px * 4)) {
        fprintf(stderr, "single-threaded and parallel decodes differ (%d %d)\n", r1, r2);
        abort();
    }
    decoded++;
    damaged += r1 == 1;
    free(one);
    free(par);
}
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: pcxrobust small.pcx ...\n"); return 2; }
    run(NULL, 0);
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { perror(argv[a]); return 2; }
        if (fseek(f, 0, SEEK_END)) return 2;
        long size = ftell(f); rewind(f);
        if (size <= 0 || size > (1 << 22)) { fclose(f); continue; }
        size_t n = (size_t)size;
        uint8_t *original = malloc(n), *d = malloc(n);
        if (!original || !d || fread(original, 1, n, f) != n) return 2;
        fclose(f);
        run(original, n);
        for (int t = 0; t < 40; t++) {   // truncations (an exact buffer: a read past the end is caught)
            size_t m = (size_t)(rnd() % n);
            uint8_t *c = malloc(m ? m : 1);
            if (!c) abort();
            memcpy(c, original, m);
            run(c, m);
            free(c);
        }
        for (int t = 0; t < 400; t++) {   // mutations: the header, the data, the palette's end of the file
            memcpy(d, original, n);
            int k = 1 + (int)(rnd() % 4);
            for (int i = 0; i < k; i++) {
                int where = (int)(rnd() % 4);
                size_t p = where == 0 ? rnd() % (n < 128 ? n : 128) : where == 1 && n > 769 ? n - 1 - rnd() % 769 : rnd() % n;
                if (rnd() & 1) d[p] ^= (uint8_t)(1u << (rnd() % 8)); else d[p] = (uint8_t)rnd();
            }
            run(d, n);
        }
        free(original); free(d);
        fprintf(stderr, "%s: %zu cases, %zu decoded\n", argv[a], cases, decoded);
    }
    printf("%zu cases, %zu decoded (%zu of them damaged)\n", cases, decoded, damaged);
    return 0;
}
