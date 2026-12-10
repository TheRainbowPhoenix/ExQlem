/* SPDX-License-Identifier: GPL-2.0-or-later
 * Generic single-core benchmark: initialization and final hashing untimed. */
#define _POSIX_C_SOURCE 200809L
#include "native_core.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#define SD 0x1000000u
static void die(const char *s)
{
    fprintf(stderr, "%s\n", s);
    exit(1);
}
static uint32_t *load(const char *path, unsigned *n, int shift)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        die(path);
    uint32_t *p = malloc(65536 * 4);
    if (!p)
        die("allocation");
    unsigned char a[4];
    *n = 0;
    size_t len;
    while ((len = fread(a, 1, 4, f))) {
        if (len != 4 || *n >= 65536)
            die("input size");
        p[(*n)++] =
            ((uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3]) >> shift;
    }
    if (ferror(f))
        die("input error");
    fclose(f);
    return p;
}
static uint64_t ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static uint64_t h(uint64_t a, uint64_t b)
{
    return (a ^ b) * UINT64_C(1099511628211);
}
static int cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
int main(int argc, char **argv)
{
    if (argc < 7)
        die("usage: bench-core PRAM XRAM YRAM PC repeats budget [REG:VALUE ...]");
    unsigned pn, xn, yn, pc = strtoul(argv[4], 0, 0), reps = strtoul(argv[5], 0, 0),
                         budget = strtoul(argv[6], 0, 0);
    if (!reps || reps > 10000 || !budget)
        die("invalid repeats/budget");
    uint32_t *p = load(argv[1], &pn, 0), *x = load(argv[2], &xn, 8), *y = load(argv[3], &yn, 8);
    uint64_t *times = calloc(reps, sizeof(*times));
    unsigned char *ram = malloc(SD);
    if (!times || !ram)
        die("allocation");
    uint64_t signature = 0, cycles = 0, fetches = 0, transfers = 0, stop = 0;
    for (unsigned i = 0; i <= reps; i++) {
        Core *d = spu_new();
        if (!d || spu_program(d, p, pn))
            die("program");
        spu_load(d, SPU_X, x, xn);
        spu_load(d, SPU_Y, y, yn);
        spu_start_pc(d, pc);
        for (int j = 7; j < argc; j++) {
            char *e;
            unsigned c = strtoul(argv[j], &e, 0);
            if (c >= 64 || *e != ':')
                die("invalid register");
            spu_setcell(d, c, strtoul(e + 1, 0, 0));
        }
        memset(ram, 0xff, SD);
        uint64_t sig = UINT64_C(14695981039346656037);
        unsigned left = budget;
        uint64_t start = ns();
        while (left && !spu_stat(d, SPU_STOP) && !spu_stat(d, SPU_IDLE)) {
            unsigned q = left < 2048 ? left : 2048, ne = spu_run(d, q);
            const Effect *e = spu_effects(d);
            for (unsigned j = 0; j < ne; j++) {
                sig = h(h(h(h(h(sig, e[j].sp), e[j].addr), e[j].value), e[j].aux), e[j].cycle);
                if (e[j].sp >= SPU_BT_WRITE) {
                    unsigned a = e[j].addr - 0x0c000000, w = e[j].aux;
                    if (a >= SD || !w || w > 4 || a > SD - w)
                        die("bus bounds");
                    uint32_t v = e[j].value;
                    if (e[j].sp == SPU_BT_WRITE) {
                        for (unsigned k = w; k;) {
                            ram[a + --k] = v;
                            v >>= 8;
                        }
                    } else {
                        v = 0;
                        for (unsigned k = 0; k < w; k++)
                            v = (v << 8) | ram[a + k];
                        spu_read_done(d, v, e[j].value);
                    }
                }
            }
            left = left - q + spu_stat(d, SPU_UNSERVED);
        }
        uint64_t elapsed = ns() - start;
        if (spu_stat(d, SPU_ERROR))
            die("DSP fault");
        for (unsigned j = 0; j < 64; j++)
            sig = h(sig, spu_cell(d, j));
        for (unsigned j = 0; j < 0xe000; j++)
            sig = h(sig, spu_get(d, SPU_X, j));
        for (unsigned j = 0; j < 0x4000; j++)
            sig = h(sig, spu_get(d, SPU_Y, j));
        for (unsigned j = 0; j < 19; j++)
            sig = h(sig, spu_stat(d, j));
        if (i && sig != signature)
            die("non-deterministic execution");
        signature = sig;
        cycles = spu_stat(d, SPU_EXECUTED);
        fetches = spu_stat(d, SPU_FETCHES);
        transfers = spu_stat(d, SPU_TRANSFERS);
        stop = spu_stat(d, SPU_STOP);
        if (i)
            times[i - 1] = elapsed;
        spu_free(d);
    }
    qsort(times, reps, sizeof(*times), cmp);
    printf("{\"median_ns\":%" PRIu64 ",\"min_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64
           ",\"cycles\":%" PRIu64 ",\"fetches\":%" PRIu64 ",\"transfers\":%" PRIu64
           ",\"stop\":%" PRIu64 ",\"signature\":\"%016" PRIx64 "\",\"reps\":%u}\n",
           times[reps / 2], times[0], times[reps - 1], cycles, fetches, transfers, stop, signature,
           reps);
    free(times);
    free(ram);
    free(p);
    free(x);
    free(y);
    return 0;
}
