/* SPDX-License-Identifier: GPL-2.0-or-later
 * Standalone ClassPad SPU2 machine-code runner. No Python, no workload hooks.
 * Host P words are raw BE32; X/Y files are BE32 with the cell in bits 31:8.
 * Optional host SDRAM implements byte-exact bus-through, not graphics. */
#include "native_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <errno.h>
#define NX 0xe000u
#define NY 0x4000u
#define NP 0xa000u
#define SD 0x1000000u
#define BASE 0x0c000000u
static void die(const char *s)
{
    fprintf(stderr, "spu-run: %s\n", s);
    exit(2);
}
static uint64_t num(const char *s)
{
    char *e;
    errno = 0;
    uint64_t v = strtoull(s, &e, 0);
    if (errno || *e || e == s)
        die("bad number");
    return v;
}
static uint32_t be(const unsigned char *p, unsigned n)
{
    uint32_t x = 0;
    while (n--)
        x = x << 8 | *p++;
    return x;
}
static void put(unsigned char *p, unsigned n, uint32_t v)
{
    while (n) {
        p[--n] = v;
        v >>= 8;
    }
}
static uint32_t *load(const char *path, unsigned cap, unsigned *count, unsigned shift)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        die(path);
    uint32_t *p = calloc(cap, 4);
    if (!p)
        die("allocation");
    unsigned char b[4];
    *count = 0;
    size_t n;
    while ((n = fread(b, 1, 4, f))) {
        if (n != 4 || *count >= cap)
            die("image size/alignment");
        p[(*count)++] = be(b, 4) >> shift;
    }
    if (ferror(f))
        die("read image");
    fclose(f);
    return p;
}
static void save(Core *d, unsigned sp, unsigned n, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        die(path);
    for (unsigned i = 0; i < n; i++) {
        unsigned char b[4];
        put(b, 4, spu_get(d, sp, i) << 8);
        if (fwrite(b, 1, 4, f) != 4)
            die("write output");
    }
    if (fclose(f))
        die("close output");
}
static void pair(const char *s, unsigned *a, unsigned *v)
{
    char *e;
    unsigned long x = strtoul(s, &e, 0);
    if (e == s || *e != ':' || x > 65535)
        die("expected ADDRESS:VALUE");
    *a = x;
    uint64_t y = num(e + 1);
    if (y > UINT32_MAX)
        die("value out of range");
    *v = y;
}
int main(int argc, char **argv)
{
    Core *d = spu_new();
    if (!d)
        die("allocation");
    unsigned char *ram = calloc(1, SD);
    if (!ram)
        die("SDRAM allocation");
    const char *pram = NULL, *xout = NULL, *yout = NULL, *sdout = NULL, *regout = NULL,
               *start = "vector";
    uint64_t budget = 1000000;
    unsigned quantum = 1024, latency = 2, n = 0, vector = 0;
    int program = 0;
    const char *fsi_path[2] = {NULL, NULL};
    FILE *fsi_file[2] = {NULL, NULL};
    unsigned fsi_capacity = 256, fsi_period = 0, fsi_channels = 1, fsi_base = 0;
    for (int j = 1; j < argc; j++) {
        const char *k = argv[j];
        if (j + 1 >= argc)
            die("missing argument");
        const char *v = argv[++j];
        unsigned a, b;
        if (!strcmp(k, "--pram")) {
            pram = v;
            uint32_t *p = load(v, NP, &n, 0);
            if (!n || spu_program(d, p, n))
                die("PRAM");
            vector = p[0] & 65535;
            free(p);
            program = 1;
        } else if (!strcmp(k, "--xram") || !strcmp(k, "--yram")) {
            unsigned sp = k[2] == 'x' ? SPU_X : SPU_Y;
            uint32_t *p = load(v, sp == SPU_X ? NX : NY, &n, 8);
            spu_load(d, sp, p, n);
            free(p);
        } else if (!strcmp(k, "--reg")) {
            pair(v, &a, &b);
            if (a >= 64)
                die("register index");
            spu_setcell(d, a, b);
        } else if (!strcmp(k, "--io") || !strcmp(k, "--x") || !strcmp(k, "--y")) {
            pair(v, &a, &b);
            spu_set(d, k[2] == 'i' ? SPU_IO : k[2] == 'x' ? SPU_X : SPU_Y, a, b);
        } else if (!strcmp(k, "--fsi-a"))
            fsi_path[0] = v;
        else if (!strcmp(k, "--fsi-b"))
            fsi_path[1] = v;
        else if (!strcmp(k, "--fsi-capacity"))
            fsi_capacity = num(v);
        else if (!strcmp(k, "--fsi-period"))
            fsi_period = num(v);
        else if (!strcmp(k, "--fsi-channels"))
            fsi_channels = num(v);
        else if (!strcmp(k, "--fsi-base"))
            fsi_base = num(v);
        else if (!strcmp(k, "--start"))
            start = v;
        else if (!strcmp(k, "--cycles"))
            budget = num(v);
        else if (!strcmp(k, "--quantum"))
            quantum = num(v);
        else if (!strcmp(k, "--bus-cycles"))
            latency = num(v);
        else if (!strcmp(k, "--out-x"))
            xout = v;
        else if (!strcmp(k, "--out-y"))
            yout = v;
        else if (!strcmp(k, "--out-sdram"))
            sdout = v;
        else if (!strcmp(k, "--out-regs"))
            regout = v;
        else if (!strcmp(k, "--sdram")) {
            FILE *f = fopen(v, "rb");
            if (!f)
                die(v);
            size_t count = fread(ram, 1, SD, f);
            if (ferror(f) || fgetc(f) != EOF)
                die("SDRAM image exceeds 16 MiB");
            fclose(f);
            (void)count;
        } else
            die("unknown option");
    }
    if (!program || !quantum || quantum > 65536 || spu_bus_latency(d, latency))
        die("need --pram, valid quantum and bus latency");
    unsigned pc = !strcmp(start, "vector") ? vector : !strcmp(start, "legacy") ? 0 : num(start);
    if (pc >= NP)
        die("PC outside PRAM");
    spu_start_pc(d, pc);
    if (spu_fsi_map(d, fsi_base))
        die("invalid FSI base");
    for (unsigned port = 0; port < 2; port++)
        if (fsi_path[port]) {
            if (!fsi_capacity || spu_fsi_config(d, port, fsi_capacity, fsi_period) ||
                spu_fsi_frame_words(d, port, fsi_channels))
                die("invalid FSI configuration");
            fsi_file[port] = fopen(fsi_path[port], "wb");
            if (!fsi_file[port])
                die("open FSI output");
        }
    uint64_t remaining = budget;
    unsigned rounds = 0;
    while (remaining && !spu_stat(d, SPU_STOP) && !spu_stat(d, SPU_IDLE)) {
        unsigned q = remaining > quantum ? quantum : remaining;
        unsigned ec = spu_run(d, q);
        const Effect *e = spu_effects(d);
        for (unsigned i = 0; i < ec; i++)
            if (e[i].sp == SPU_BT_WRITE || e[i].sp == SPU_BT_READ) {
                unsigned a = e[i].addr - BASE, w = e[i].aux;
                if (a >= SD || !w || w > 4 || a > SD - w)
                    die("invalid bus effect");
                if (e[i].sp == SPU_BT_WRITE)
                    put(ram + a, w, e[i].value);
                else
                    spu_read_done(d, be(ram + a, w), e[i].value);
            } else if (e[i].sp == SPU_FSI_TX) {
                unsigned port = e[i].addr;
                if (port < 2 && fsi_file[port]) {
                    unsigned char b[3];
                    put(b, 3, e[i].value);
                    if (fwrite(b, 1, 3, fsi_file[port]) != 3)
                        die("write FSI output");
                }
            }
        remaining = remaining - q + spu_stat(d, SPU_UNSERVED);
        if (++rounds == 10000000)
            die("round cap");
    }
    if (regout) {
        FILE *f = fopen(regout, "wb");
        if (!f)
            die(regout);
        for (unsigned i = 0; i < 64; i++) {
            unsigned char b[4];
            put(b, 4, spu_cell(d, i));
            if (fwrite(b, 1, 4, f) != 4)
                die("register output");
        }
        if (fclose(f))
            die("register output close");
    }
    if (xout)
        save(d, SPU_X, NX, xout);
    if (yout)
        save(d, SPU_Y, NY, yout);
    if (sdout) {
        FILE *f = fopen(sdout, "wb");
        if (!f || fwrite(ram, 1, SD, f) != SD || fclose(f))
            die("SDRAM output");
    }
    printf("{\"program\":\"%s\",\"start_pc\":%u,\"pc\":%" PRIu64 ",\"stop\":%" PRIu64
           ",\"idle_loop\":%" PRIu64 ",\"error\":%" PRIu64 ",\"fault_word\":%" PRIu64
           ",\"cycles\":%" PRIu64 ",\"executed\":%" PRIu64 ",\"fetches\":%" PRIu64
           ",\"transfers\":%" PRIu64
           ",\"com0\":%u,\"com7\":%u,\"r4\":%u,\"remaining_grant\":%" PRIu64 "}\n",
           pram, pc, spu_stat(d, SPU_PC), spu_stat(d, SPU_STOP), spu_stat(d, SPU_IDLE),
           spu_stat(d, SPU_ERROR), spu_stat(d, SPU_FAULT_WORD), spu_stat(d, SPU_CYCLES),
           spu_stat(d, SPU_EXECUTED), spu_stat(d, SPU_FETCHES), spu_stat(d, SPU_TRANSFERS),
           spu_get(d, SPU_IO, 0xff4e), spu_get(d, SPU_IO, 0xff55), spu_cell(d, 4), remaining);
    for (unsigned port = 0; port < 2; port++)
        if (fsi_file[port]) {
            if (fclose(fsi_file[port]))
                die("close FSI output");
            fprintf(stderr,
                    "FSI%u accepted=%" PRIu64 " drained=%" PRIu64 " overflow=%" PRIu64
                    " underrun=%" PRIu64 " queued=%" PRIu64 "\n",
                    port, spu_fsi_stat(d, port, 1), spu_fsi_stat(d, port, 2),
                    spu_fsi_stat(d, port, 3), spu_fsi_stat(d, port, 4), spu_fsi_stat(d, port, 0));
        }
    int rc = spu_stat(d, SPU_ERROR) != 0;
    spu_free(d);
    free(ram);
    return rc;
}
