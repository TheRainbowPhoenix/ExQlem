/* SPDX-License-Identifier: GPL-2.0-or-later
 * ClassPad SPU2 pure-C QEMU TCG integration. No Python runtime. Workers own
 * DSP state during a grant; only the vCPU callback accesses QEMU memory.
 * Experimental: SH4 TB-count scheduling; not a native sysbus device. */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <inttypes.h>
#include "qemu-plugin.h"
#include "native_core.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
#define GLOBAL 0xfe2ffc00u
#define CPG 0x04150000u
#define FSI 0xfe3c0000u
static const unsigned sizes[] = {0x28000, 0x38000, 0xc000}, offsets[] = {0, 0x40000, 0x80000};
static unsigned bank[4], cpg[64], global_reset, rst[2] = {1, 1}, hold[2] = {1, 1};
static uint64_t ticks, quantum = 8192, worker_quantum = 32768, cpu_default = 58982400,
                       pll_default = 117964800, pll2, old_cpu, old_spu;
static unsigned vector_start, latency = 2;
static bool failed;
static unsigned fsi_core = 1, fsi_capacity = 256, fsi_period = 0, fsi_base = 0, fsi_channels = 1;
static FILE *fsi_raw[2], *fsi_dac[2];
static unsigned fsi_rate, fsi_hz, fsi_threshold = 32, fsi_bit = 0, fsi_vector = 4;
static uint64_t fsi_limit, fsi_written[2], fsi_captured_silent[2];
static bool fsi_started[2], fsi_native, fsi_register_irq;
static uint32_t fsi_frame[8];
static uint64_t fsi_native_frames, fsi_native_rejected;

static bool fsi_clocked_port(unsigned port)
{
    return fsi_dac[port] || (fsi_native && port == 0);
}
static unsigned mailbox_irq;
static GByteArray *buf, *write_buf;
typedef struct {
    Core *core;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake, done;
    unsigned job, n, ready, quit;
    uint64_t rem, requested;
} Worker;
static Worker w[2];
/* Physical memory access is confined to the SH4 callback thread. */

static uint32_t read_big_endian(const unsigned char *p, unsigned n)
{
    uint32_t x = 0;
    while (n--)
        x = x << 8 | *p++;
    return x;
}
static bool read_physical_buffer(uint32_t a, unsigned n)
{
    if (qemu_plugin_read_memory_hwaddr(a, buf, n) == QEMU_PLUGIN_HWADDR_OPERATION_OK)
        return true;
    fprintf(stderr, "SPU: physical read fault %08x/%u\n", a, n);
    failed = true;
    return false;
}
static uint32_t read_physical_word(uint32_t a, unsigned n)
{
    return read_physical_buffer(a, n) ? read_big_endian(buf->data, n) : 0;
}
static void write_physical_word(uint32_t a, unsigned n, uint32_t v)
{
    unsigned char b[4];
    for (unsigned j = 0; j < n; j++)
        b[n - j - 1] = v >> (8 * j);
    g_byte_array_set_size(write_buf, n);
    memcpy(write_buf->data, b, n);
    if (qemu_plugin_write_memory_hwaddr(a, write_buf) != QEMU_PLUGIN_HWADDR_OPERATION_OK) {
        fprintf(stderr, "SPU: physical write fault %08x/%u\n", a, n);
        failed = true;
    }
}
static unsigned is_mapped_io(unsigned a)
{
    return a == 0xff00 || a == 0xff01 || a == 0xff02 || a == 0xff04 || a == 0xff05 || a == 0xff06 ||
           (a >= 0xff09 && a <= 0xff0b) || (a >= 0xff10 && a <= 0xff17) ||
           (a >= 0xff20 && a <= 0xff23) || (a >= 0xff40 && a <= 0xff43) ||
           (a >= 0xff46 && a <= 0xff5d) || (a >= 0xff80 && a <= 0xff96 && ((a - 0xff80) % 8) < 7) ||
           (a >= 0xffa0 && a <= 0xffa9 && ((a - 0xffa0) % 4) < 2);
}
static bool is_fsi_io(unsigned a)
{
    unsigned off = a - fsi_base;
    return off <= 0x0b || (off >= 0x10 && off <= 0x1b) || (off >= 0x80 && off <= 0x86);
}
static uint32_t host_io_address(unsigned i, unsigned a)
{
    return GLOBAL + (a < 0xff40 ? 0 : i * 0x100000) + 4 * (a - 0xff00);
}
/* Each worker owns its core during a grant; it never calls QEMU. */

static void *worker_main(void *opaque)
{
    Worker *p = opaque;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (!p->job && !p->quit)
            pthread_cond_wait(&p->wake, &p->lock);
        if (p->quit)
            break;
        unsigned n = p->job;
        Core *d = p->core;
        pthread_mutex_unlock(&p->lock);
        unsigned e = spu_run(d, n);
        pthread_mutex_lock(&p->lock);
        p->n = e;
        p->job = 0;
        p->ready = 1;
        pthread_cond_signal(&p->done);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}
static void submit_grant(unsigned i, unsigned n)
{
    Worker *p = &w[i];
    pthread_mutex_lock(&p->lock);
    p->job = n;
    p->ready = 0;
    pthread_cond_signal(&p->wake);
    pthread_mutex_unlock(&p->lock);
}
static void wait_for_grant(unsigned i)
{
    Worker *p = &w[i];
    pthread_mutex_lock(&p->lock);
    while (!p->ready)
        pthread_cond_wait(&p->done, &p->lock);
    pthread_mutex_unlock(&p->lock);
}
#define S(k) spu_stat(d, k)
/* Core lifetime, reset and snapshot of guest PRAM/XRAM/YRAM. */

static void log_core_stats(unsigned i)
{
    Core *d = w[i].core;
    if (!d)
        return;
    fprintf(stderr,
            "SPU: stats {'core': %u, 'thread': 'DSP%u_C', 'cycles': %" PRIu64
            ", 'executed': %" PRIu64 ", 'granted': %" PRIu64 ", 'transfers': %" PRIu64
            ", 'pc': %" PRIu64 ", 'stop': %" PRIu64 ", 'unknowns': ",
            i, i, S(SPU_CYCLES), S(SPU_EXECUTED), w[i].requested, S(SPU_TRANSFERS), S(SPU_PC),
            S(SPU_STOP));
    if (S(SPU_ERROR))
        fprintf(stderr, "{'native-error-%" PRIu64 "-word-%08" PRIx64 "': 1}", S(SPU_ERROR),
                S(SPU_FAULT_WORD));
    else
        fputs("{}", stderr);
    fprintf(stderr,
            ", 'backend': 'pure-c', 'fetches': %" PRIu64 ", 'xreads': %" PRIu64
            ", 'yreads': %" PRIu64 ", 'bus_latency': %" PRIu64 "}\n",
            S(SPU_FETCHES), S(SPU_X_READS), S(SPU_Y_READS), S(SPU_LATENCY));
}
static void reset_core(unsigned i)
{
    log_core_stats(i);
    if (w[i].core && getenv("SPU_XDUMP")) {
        unsigned xa = strtoul(getenv("SPU_XDUMP"), NULL, 0), xn = 64;
        for (unsigned k = 0; k < xn; k++) {
            if (k % 8 == 0)
                fprintf(stderr, "%sSPU: DSP%u X %04x:", k ? "\n" : "", i, xa + k);
            fprintf(stderr, " %06x", spu_get(w[i].core, SPU_X, xa + k));
        }
        fputc('\n', stderr);
    }
    if (w[i].core)
        fprintf(stderr, "SPU: DSP%u irq entries %" PRIu64 "\n", i, spu_irq_entries(w[i].core));
    if (w[i].core) {
        if (i == fsi_core)
            for (unsigned j = 0; j < 2; j++)
                if (fsi_raw[j] || fsi_clocked_port(j)) {
                    fprintf(stderr,
                            "SPU: FSI%u accepted=%" PRIu64 " drained=%" PRIu64 " overflow=%" PRIu64
                            " underrun=%" PRIu64 " queued=%" PRIu64 "\n",
                            j, spu_fsi_stat(w[i].core, j, 1), spu_fsi_stat(w[i].core, j, 2),
                            spu_fsi_stat(w[i].core, j, 3), spu_fsi_stat(w[i].core, j, 4),
                            spu_fsi_stat(w[i].core, j, 0));
                    if (fsi_raw[j])
                        fflush(fsi_raw[j]);
                    if (fsi_dac[j]) {
                        fflush(fsi_dac[j]);
                        fprintf(stderr,
                                "SPU: DAC%u frames=%" PRIu64 " silent=%" PRIu64 " irqs=%" PRIu64
                                " entries=%" PRIu64 " captured_words=%" PRIu64 "\n",
                                j, spu_fsi_stat(w[i].core, j, 5), spu_fsi_stat(w[i].core, j, 6),
                                spu_fsi_stat(w[i].core, j, 7), spu_irq_entries(w[i].core),
                                fsi_written[j]);
                        fprintf(stderr, "SPU: DAC%u captured_silent_words=%" PRIu64 "\n", j,
                                fsi_captured_silent[j]);
                    }
                    fsi_started[j] = false;
                }
        spu_free(w[i].core);
    }
    w[i].core = NULL;
    w[i].rem = w[i].requested = 0;
}
static void start_core(unsigned i)
{
    if (!global_reset || rst[i] || hold[i] || w[i].core)
        return;
    static bool bank_note;
    if (!bank_note &&
        (bank[0] != 255 || bank[1] != 0xff00 || bank[2] != 255 || bank[3] != 0xff00)) {
        bank_note = true;
        fprintf(stderr, "SPU: bank profile %x %x %x %x: modelled as full-size memories\n", bank[0],
                bank[1], bank[2], bank[3]);
    }
    if ((bank[0] != 255 || bank[1] != 0xff00 || bank[2] != 255 || bank[3] != 0xff00) &&
        getenv("SPU_STRICT_BANKS")) {
        fprintf(stderr, "SPU: DSP%u refused unsupported bank profile %x %x %x %x\n", i, bank[0],
                bank[1], bank[2], bank[3]);
        return;
    }
    Core *d = spu_new();
    if (!d) {
        failed = true;
        return;
    }
    uint32_t *p = malloc(sizes[1]);
    if (!p) {
        spu_free(d);
        failed = true;
        return;
    }
    uint32_t base = 0xfe200000 + i * 0x100000;
    unsigned pc = 0;
    for (unsigned r = 0; r < 3; r++) {
        if (!read_physical_buffer(base + offsets[r], sizes[r])) {
            free(p);
            spu_free(d);
            return;
        }
        for (unsigned j = 0; j < sizes[r] / 4; j++)
            p[j] = read_big_endian(buf->data + 4 * j, 4) >> (r ? 8 : 0);
        if (!r) {
            pc = p[0] & 65535;
            if (spu_program(d, p, sizes[r] / 4)) {
                free(p);
                spu_free(d);
                failed = true;
                return;
            }
        } else
            spu_load(d, r - 1, p, sizes[r] / 4);
    }
    free(p);
    /* SPUSTS resets to 0x300000 (CPU73050 model); DSP firmware polls bits 22:20. */
    if (!read_physical_word(host_io_address(i, 0xff5d), 4) && !getenv("SPU_NO_STS"))
        write_physical_word(host_io_address(i, 0xff5d), 4, 0x300000);
    for (unsigned a = 0xff00; a <= 0xffa9; a++)
        if (is_mapped_io(a))
            spu_set(d, SPU_IO, a,
                    read_physical_word(host_io_address(i, a), 4) >> (a == 0xff0a ? 8 : 0));
    spu_bus_latency(d, latency);
    if (vector_start)
        spu_start_pc(d, pc);
    if (mailbox_irq) {
        spu_irq_route(d, 16, 3);
        /* DMA channel c completes as IEVENT bit 4*c, serviced by the same vector-3 entry
         * (PM 0x1fa3, handler 0x14da) as the mailbox. */
        for (unsigned c = 0; c < 3; c++)
            spu_irq_route(d, 4 * c, 3);
    }
    if (i == fsi_core) {
        spu_fsi_map(d, fsi_base);
        for (unsigned j = 0; j < 2; j++)
            if (fsi_raw[j] || fsi_clocked_port(j)) {
                spu_fsi_config(d, j, fsi_capacity, fsi_period);
                spu_fsi_frame_words(d, j, fsi_channels);
                if (fsi_clocked_port(j)) {
                    spu_fsi_clock(d, j, fsi_hz, fsi_rate);
                    if (fsi_register_irq)
                        spu_fsi_register_irq(d, j, fsi_threshold, fsi_vector);
                    else
                        spu_fsi_irq(d, j, fsi_threshold, fsi_bit, fsi_vector);
                }
            }
    }
    if (i == fsi_core && fsi_register_irq) {
        for (unsigned off = 0; off <= 0x86; off++) {
            if (is_fsi_io(fsi_base + off) && off != 2 && off != 18 && off != 9 && off != 25)
                spu_set(d, SPU_IO, fsi_base + off, read_physical_word(FSI + 4 * off, 4));
        }
    }
    w[i].core = d;
    fprintf(stderr, "SPU: DSP%u started pure-c PC=%04x\n", i, vector_start ? pc : 0);
}
/* Clock estimate and cycle grants: this is not virtual-time scheduling. */

static void calculate_clock_rates(uint64_t *cpu, uint64_t *spu)
{
    unsigned fll = cpg[0x50 / 4], frq = cpg[0], clk = cpg[0x3c / 4], mul = fll & 0x7ff;
    if (((fll >> 14) & 3) == 1)
        mul /= 2;
    uint64_t pll = mul && frq ? 32768ull * mul * (((frq >> 24) & 63) + 1) : pll_default;
    *cpu = mul && frq ? pll >> (((frq >> 20) & 15) + 1) : cpu_default;
    uint64_t source[] = {mul && frq ? pll / 2 : pll, pll2, 0, 0};
    /* ROM: MSTPCR2 bit 9 stops the SPU module, SPUCLKCR bit 8 gates its clock,
     * bit 7 selects the source (0 PLL1, 1 PLL2) and bits 5:0 divide it. */
    bool gated = (cpg[0x38 / 4] & 0x200) || (clk & 0x100);
    *spu = gated ? 0 : source[(clk >> 7) & 1] / ((clk & 63) + 1);
}
/* All workers are stopped before applying ordered effects to guest memory. */

/* DSP DMA channel c (IO 0xff80 + 8c: SBAR SAR DBAR DAR TCR SHPRI CHCR; ring LSA/LEA at
 * 0xffa0 + 4c). Observed ROM use: SBAR = ring base >> 8, SAR = low 24 bits of the current
 * SDRAM byte address, DAR = byte offset in the core window (X words live at +0x40000),
 * LSA/LEA bound the destination ring, TCR counts 24-bit words filled from packed bytes.
 * Completion is immediate: TE (CHCR bit 1) is set and DE cleared. Semantics are inferred. */
static void dsp_dma(unsigned i, unsigned c)
{
    Core *d = w[i].core;
    unsigned r = 0xff80 + 8 * c;
    unsigned sbar = spu_get(d, SPU_IO, r), sar = spu_get(d, SPU_IO, r + 1);
    unsigned dar = spu_get(d, SPU_IO, r + 3), tcr = spu_get(d, SPU_IO, r + 4);
    unsigned chcr = spu_get(d, SPU_IO, r + 6);
    unsigned lsa = spu_get(d, SPU_IO, 0xffa0 + 4 * c), lea = spu_get(d, SPU_IO, 0xffa1 + 4 * c);
    uint32_t base = 0xfe200000 + i * 0x100000;
    /* Ring mode: the engine keeps its own write position inside LSA..LEA; the firmware reprograms
     * DAR with the ring start before each refill, so continue where the last transfer ended. */
    static unsigned ring_dar[2][3], ring_first[2][3];
    if (lea && getenv("SPU_RINGPTR") == NULL) {
        if (ring_first[i][c] == dar && ring_dar[i][c])
            dar = ring_dar[i][c];
        else
            ring_first[i][c] = dar;
    }
    if (getenv("SPU_TRACE"))
        fprintf(stderr,
                "SPU: dsp%u dma%u sbar=%06x sar=%06x dar=%06x tcr=%x chcr=%06x ring=%x-%x\n", i, c,
                sbar, sar, dar, tcr, chcr, lsa, lea);
    if (sbar && tcr && dar >= offsets[1] && dar < offsets[1] + sizes[1] && tcr < 0x10000) {
        uint32_t src = ((sbar >> 16) << 24) | (sar & 0xffffff);
        unsigned nbytes = tcr * 4, nwords = nbytes / 3, advance = nbytes;
        /* Debug: also stage the rest of the ring (the source stream is contiguous, so the
         * firmware's own later refills rewrite identical words). */
        if (getenv("SPU_PREFILL") && lea && dar - offsets[1] < lea &&
            (lea - (dar - offsets[1])) / 4 > nwords) {
            nwords = (lea - (dar - offsets[1])) / 4;
            nbytes = nwords * 3;
        }
        uint8_t *tmp = malloc(nbytes);
        if (tmp && read_physical_buffer(src, nbytes)) {
            memcpy(tmp, buf->data, nbytes);
            for (unsigned k = 0; k < nwords; k++) {
                static int pack = -1;
                if (pack < 0)
                    pack = getenv("SPU_PACK") ? atoi(getenv("SPU_PACK")) : 0;
                unsigned b0 = tmp[3 * k], b1 = tmp[3 * k + 1], b2 = tmp[3 * k + 2];
                unsigned v = pack == 1 ? (b2 << 16 | b1 << 8 | b0) : (b0 << 16 | b1 << 8 | b2);
                unsigned idx = (dar - offsets[1]) / 4;
                spu_set(d, SPU_X, idx, v);
                write_physical_word(base + dar, 4, v << 8);
                dar += 4;
                if (lea && dar - offsets[1] >= lea)
                    dar = offsets[1] + lsa;
            }
            sar = (sar + advance) & 0xffffff;
        }
        free(tmp);
        spu_set(d, SPU_IO, r + 1, sar);
        spu_set(d, SPU_IO, r + 3, dar);
        ring_dar[i][c] = dar;
    }
    spu_set(d, SPU_IO, r + 4, 0);
    spu_set(d, SPU_IO, r + 6, (chcr & ~1u) | 2);
    if (mailbox_irq) {
        spu_set(d, SPU_IO, 0xff4b, 1u << (4 * c));
        if (getenv("SPU_HACK21") && c == 0) {
            spu_irq_route(d, 21 - i, 2);
            spu_set(d, SPU_IO, 0xff10 + i,
                    (spu_get(d, SPU_IO, 0xff10 + i) & ~0x700000u) | 0x200000u);
            spu_set(d, SPU_IO, 0xff4b, 1u << (21 - i));
        }
        if (getenv("SPU_PCTRACE") && c == 0) {
            static const unsigned hs[] = {0xae,   0x1e1,  0x4fc,  0x57a, 0xb99,  0x1492,
                                          0x1394, 0x1462, 0x123e, 0x21e, 0x0d90, 0x0daa};
            for (unsigned k = 0; k < 20000; k++) {
                spu_run(d, 1);
                unsigned pc = spu_stat(d, SPU_PC);
                for (unsigned h = 0; h < sizeof hs / sizeof *hs; h++)
                    if (pc == hs[h])
                        fprintf(stderr, "SPU: hit %04x step %u\n", pc, k);
            }
        }
        if (getenv("SPU_TRACE"))
            fprintf(stderr,
                    "SPU: dsp%u dma%u done, irq entries so far %" PRIu64 " masks %06x %06x\n", i, c,
                    spu_irq_entries(d), spu_get(d, SPU_IO, 0xff49), spu_get(d, SPU_IO, 0xff4a));
    }
}
static void flush_core_effects(unsigned i)
{
    Core *d = w[i].core;
    const Effect *es = spu_effects(d);
    uint32_t base = 0xfe200000 + i * 0x100000;
    for (unsigned j = 0; j < w[i].n; j++) {
        const Effect *e = &es[j];
        unsigned a = e->addr, v = e->value;
        if (e->sp == SPU_X || e->sp == SPU_Y) {
            unsigned r = e->sp + 1;
            if (e->sp == SPU_X && a < 0x100 && getenv("SPU_TRACE"))
                fprintf(stderr, "SPU: dsp%u X[%04x] <= %06x\n", i, a, v);
            if (a < sizes[r] / 4)
                write_physical_word(base + offsets[r] + a * 4, 4, v << 8);
        } else if (e->sp == SPU_IO) {
            if (getenv("SPU_TRACE") && a >= 0xff00 &&
                (a < 0xff4b || a > 0xff4f || getenv("SPU_TRACE_ALL")))
                fprintf(stderr, "SPU: dsp%u io %04x <= %06x\n", i, a, v);
            if ((a == 0xff86 || a == 0xff8e || a == 0xff96) && (v & 1)) {
                spu_set(d, SPU_IO, a, v);
                dsp_dma(i, (a - 0xff86) / 8);
            }
            if (a == 0xff4c) {
                /* DSP acknowledge: clears the IESETD bits the SH4 raised (bit 16 = mailbox)
                 * so the ROM's "wait for IESETD[16] clear" before the next command ends. */
                uint32_t set = host_io_address(i, 0xff4b);
                write_physical_word(set, 4, read_physical_word(set, 4) & v);
            }
            if (is_mapped_io(a))
                write_physical_word(host_io_address(i, a), 4, v << (a == 0xff0a ? 8 : 0));
            else if (i == fsi_core && fsi_register_irq && is_fsi_io(a))
                write_physical_word(FSI + 4 * (a - fsi_base), 4, spu_get(d, SPU_IO, a));
        } else if (e->sp == SPU_FSI_TX) {
            if (i == fsi_core && a < 2 && fsi_raw[a]) {
                unsigned char b[3] = {v >> 16, v >> 8, v};
                if (fwrite(b, 1, 3, fsi_raw[a]) != 3) {
                    failed = true;
                    fprintf(stderr, "SPU: FSI capture write failed\n");
                }
            }
        } else if (e->sp == SPU_FSI_DAC) {
            if (i == fsi_core && a == 0 && fsi_native) {
                unsigned channel = e->aux & 0xff;
                if (channel < fsi_channels) {
                    fsi_frame[channel] = v;
                    if (channel + 1 == fsi_channels) {
                        if (qemu_plugin_exword_fsi_frame(fsi_rate, fsi_channels, fsi_frame))
                            fsi_native_frames++;
                        else
                            fsi_native_rejected++;
                    }
                }
            }
            if (i == fsi_core && a < 2 && fsi_dac[a] &&
                (!fsi_limit || fsi_written[a] < fsi_limit * fsi_channels)) {
                unsigned char b[3] = {v >> 16, v >> 8, v};
                if (fwrite(b, 1, 3, fsi_dac[a]) != 3)
                    failed = true;
                fsi_written[a]++;
                if (e->aux & 0x100)
                    fsi_captured_silent[a]++;
            }
        } else if (e->sp == SPU_BT_WRITE)
            write_physical_word(a, e->aux, v);
        else if (e->sp == SPU_BT_READ) {
            spu_read_done(d, read_physical_word(a, e->aux), v);
            for (unsigned r = 0xff5a; r <= 0xff5c; r++)
                write_physical_word(host_io_address(i, r), 4, spu_get(d, SPU_IO, r));
        }
    }
    if (i == fsi_core && fsi_register_irq) {
        /* Publish hardware-produced FIFO occupancy and pending bits to SH4. */
        const unsigned status[] = {2, 18, 0x80, 0x81, 0x82};
        for (unsigned k = 0; k < sizeof(status) / sizeof(status[0]); k++)
            write_physical_word(FSI + 4 * status[k], 4, spu_get(d, SPU_IO, fsi_base + status[k]));
    }
}
static bool core_can_run(unsigned i)
{
    Core *d = w[i].core;
    if (!d || hold[i] || rst[i] || spu_stat(d, SPU_ERROR))
        return false;
    return !spu_stat(d, SPU_STOP) ||
           (spu_stat(d, SPU_STOP) == 2 &&
            (mailbox_irq || (i == fsi_core && (fsi_clocked_port(0) || fsi_clocked_port(1))))) ||
           (i == fsi_core && (fsi_started[0] || fsi_started[1]));
}
static void grant_dsp_cycles(uint64_t n)
{
    uint64_t cpu, spu;
    calculate_clock_rates(&cpu, &spu);
    if (cpu != old_cpu || spu != old_spu) {
        fprintf(stderr, "SPU: clock CPU=%" PRIu64 " SPU=%" PRIu64 "\n", cpu, spu);
        old_cpu = cpu;
        old_spu = spu;
    }
    if (!cpu || !spu)
        return;
    uint64_t left[2] = {0, 0};
    for (unsigned i = 0; i < 2; i++)
        if (core_can_run(i)) {
            uint64_t t = n * spu + w[i].rem;
            left[i] = t / cpu;
            w[i].rem = t % cpu;
            w[i].requested += left[i];
        }
    for (unsigned round = 0; left[0] || left[1]; round++) {
        if (round == 256) {
            fprintf(stderr, "SPU: excessive callback grant; stopping\n");
            failed = true;
            return;
        }
        unsigned jobs[2] = {0, 0};
        for (unsigned i = 0; i < 2; i++)
            if (left[i]) {
                jobs[i] = left[i] > worker_quantum ? worker_quantum : left[i];
                submit_grant(i, jobs[i]);
            }
        for (unsigned i = 0; i < 2; i++)
            if (jobs[i])
                wait_for_grant(i); /* All DSP workers stopped before applying memory effects. */
        for (unsigned i = 0; i < 2; i++)
            if (jobs[i]) {
                flush_core_effects(i);
                Core *d = w[i].core;
                if (i == fsi_core)
                    for (unsigned j = 0; j < 2; j++)
                        if (fsi_clocked_port(j)) {
                            unsigned prefill = fsi_register_irq ? (fsi_threshold + 1) * fsi_channels
                                                                : fsi_capacity;
                            if (!fsi_started[j] && spu_fsi_stat(d, j, 0) >= prefill) {
                                spu_fsi_enable(d, j, 1);
                                fsi_started[j] = true;
                            }
                            if (fsi_dac[j] && fsi_written[j] && fsi_written[j] % 1024 < 256)
                                fflush(fsi_dac[j]);
                            if (fsi_dac[j] && fsi_limit &&
                                fsi_written[j] >= fsi_limit * fsi_channels) {
                                fflush(fsi_dac[j]);
                            }
                        }
                left[i] = core_can_run(i) ? left[i] - jobs[i] + spu_stat(d, SPU_UNSERVED) : 0;
            }
    }
}
/* Observe SH4 stores and synchronize core RAM and reset/control latches. */

static void observe_host_store(uint32_t a, unsigned n, unsigned v)
{
    if (fsi_register_irq && a >= FSI && a < FSI + 0x300) {
        unsigned off = (a - FSI) / 4;
        Core *d = w[fsi_core].core;
        if (d && is_fsi_io(fsi_base + off)) {
            if (n != 4)
                v = read_physical_word(a & ~3u, 4);
            spu_set(d, SPU_IO, fsi_base + off, v);
        }
        return;
    }
    if (n != 4) {
        if (a >= 0xfe200000 && (a & 0xfffff) < 0x90000) {
            a &= ~3u;
            v = read_physical_word(a, 4);
        } else
            return;
    }
    if (a >= CPG && a < CPG + 0x100) {
        if (getenv("SPU_TRACE"))
            fprintf(stderr, "SPU: store cpg+%02x = %08x\n", a - CPG, v);
        cpg[(a - CPG) / 4] = v;
        return;
    }
    unsigned i = (a >> 20) & 1, off = a & 0xfffff;
    Core *d = w[i].core;
    if (off < 0xffc00 && off >= 0x40000 && getenv("SPU_TRACE_MEM")) {
        static unsigned mem_logged;
        if (mem_logged++ < 3000)
            fprintf(stderr, "SPU: store bank%u mem+%05x = %08x\n", i, off, v);
    }
    if (off >= 0xffc00 && getenv("SPU_TRACE"))
        fprintf(stderr, "SPU: store bank%u ctl+%03x = %08x\n", i, off - 0xffc00, v);
    if (off >= 0xffc00 && off < 0xffd00) {
        unsigned r = off - 0xffc00;
        if (r == 0 || r == 4 || r == 16 || r == 20)
            bank[(r >> 4) * 2 + ((r >> 2) & 1)] = v;
        if (r == 0x24) {
            global_reset = v & 1;
            if (!global_reset)
                for (unsigned j = 0; j < 2; j++) {
                    reset_core(j);
                    rst[j] = hold[j] = 1;
                    write_physical_word(host_io_address(j, 0xff40), 4, 1);
                    write_physical_word(host_io_address(j, 0xff41), 4, 1);
                }
        }
        for (unsigned j = 0; j < 2; j++)
            if (w[j].core)
                spu_set(w[j].core, SPU_IO, 0xff00 + r / 4, v >> (r == 0x28 ? 8 : 0));
        return;
    }
    if (off >= 0xffd00) {
        unsigned r = off - 0xffd00;
        if (r == 0) {
            rst[i] = v & 1;
            if (rst[i])
                reset_core(i);
            else
                start_core(i);
        } else if (r == 4) {
            hold[i] = v & 1;
            if (hold[i])
                reset_core(i);
            else
                start_core(i);
        } else if (d)
            spu_set(d, SPU_IO, 0xff40 + r / 4, v);
        return;
    }
    if (d)
        for (unsigned r = 0; r < 3; r++)
            if (off >= offsets[r] && off - offsets[r] < sizes[r]) {
                unsigned j = (off - offsets[r]) / 4;
                if (!r)
                    spu_word(d, j, v);
                else
                    spu_set(d, r - 1, j, v >> 8);
                return;
            }
}
/* QEMU TCG instrumentation and plugin lifecycle. */

static void on_tb_execution(unsigned cpu, void *opaque)
{
    (void)cpu;
    if (failed)
        return;
    ticks += (uintptr_t)opaque;
    if (ticks >= quantum) {
        uint64_t n = ticks;
        ticks = 0;
        grant_dsp_cycles(n);
    }
}
static void on_memory_store(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t addr, void *opaque)
{
    (void)cpu;
    (void)opaque;
    if (failed)
        return;
    uint32_t a = addr;
    if ((a & 0x1fffff00u) == CPG)
        a &= 0x1fffffffu;
    else if (a < 0xfe200000 || a >= 0xfe400000)
        return;
    unsigned n = 1u << qemu_plugin_mem_size_shift(info);
    if (n > 4) {
        if (getenv("SPU_TRACE_MEM"))
            fprintf(stderr, "SPU: wide store %u bytes at %08x\n", n, a);
        return;
    }
    qemu_plugin_mem_value v = qemu_plugin_mem_get_value(info);
    observe_host_store(a, n, n == 1 ? v.data.u8 : n == 2 ? v.data.u16 : v.data.u32);
}
static void instrument_tb(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    (void)id;
    size_t n = qemu_plugin_tb_n_insns(tb);
    qemu_plugin_register_vcpu_tb_exec_cb(tb, on_tb_execution, QEMU_PLUGIN_CB_NO_REGS, (void *)n);
    for (size_t i = 0; i < n; i++)
        qemu_plugin_register_vcpu_mem_cb(qemu_plugin_tb_get_insn(tb, i), on_memory_store,
                                         QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_W, NULL);
}
static void shutdown_plugin(qemu_plugin_id_t id, void *opaque)
{
    (void)id;
    (void)opaque;
    for (unsigned i = 0; i < 2; i++) {
        pthread_mutex_lock(&w[i].lock);
        w[i].quit = 1;
        pthread_cond_signal(&w[i].wake);
        pthread_mutex_unlock(&w[i].lock);
        pthread_join(w[i].thread, NULL);
        reset_core(i);
        pthread_cond_destroy(&w[i].wake);
        pthread_cond_destroy(&w[i].done);
        pthread_mutex_destroy(&w[i].lock);
    }
    for (unsigned j = 0; j < 2; j++) {
        if (fsi_raw[j])
            fclose(fsi_raw[j]);
        if (fsi_dac[j])
            fclose(fsi_dac[j]);
    }
    if (fsi_native)
        fprintf(stderr, "SPU: native FSI frames=%" PRIu64 " rejected=%" PRIu64 "\n",
                fsi_native_frames, fsi_native_rejected);
    g_byte_array_unref(buf);
    g_byte_array_unref(write_buf);
}
static uint64_t read_env_number(const char *n, uint64_t def)
{
    const char *p = getenv(n);
    if (!p)
        return def;
    char *e;
    uint64_t x = strtoull(p, &e, 0);
    if (*e) {
        fprintf(stderr, "SPU: bad %s\n", n);
        return 0;
    }
    return x;
}
QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc,
                                           char **argv)
{
    if (!info->system_emulation || strcmp(info->target_name, "sh4eb"))
        return -1;
    for (int i = 0; i < argc; i++)
        if (strncmp(argv[i], "path=", 5))
            return -1;
    const char *mode = getenv("SPU_START_MODE");
    if (mode && strcmp(mode, "legacy") && strcmp(mode, "vector"))
        return -1;
    vector_start = mode && !strcmp(mode, "vector");
    mode = getenv("SPU_BACKEND");
    if (mode && strcmp(mode, "native") && strcmp(mode, "auto")) {
        fprintf(stderr, "SPU: this plugin is pure C; use separate reference plugin\n");
        return -1;
    }
    quantum = read_env_number("SPU_TB_QUANTUM", 8192);
    worker_quantum = read_env_number("SPU_NATIVE_QUANTUM", 32768);
    latency = read_env_number("SPU_BUS_CYCLES", 2);
    cpu_default = read_env_number("SPU_CPU_HZ", 58982400);
    pll_default = read_env_number("SPU_PLL1_HZ", 117964800);
    pll2 = read_env_number("SPU_PLL2_HZ", 117964800);
    if (!quantum || quantum > 65536 || !worker_quantum || worker_quantum > 65536 || !latency ||
        latency > 65536 || !cpu_default)
        return -1;
    fsi_core = read_env_number("SPU_FSI_CORE", 1);
    fsi_capacity = read_env_number("SPU_FSI_CAPACITY", 256);
    fsi_period = read_env_number("SPU_FSI_PERIOD", 0);
    fsi_base = read_env_number("SPU_FSI_BASE", 0);
    fsi_channels = read_env_number("SPU_FSI_CHANNELS", 1);
    if (!fsi_channels || fsi_channels > 8 || fsi_capacity % fsi_channels || fsi_core > 1 ||
        !fsi_capacity || fsi_capacity > 511 || fsi_base > 0xfec0 || (fsi_base & 15))
        return -1;
    for (unsigned j = 0; j < 2; j++) {
        const char *path = getenv(j ? "SPU_FSI_B_RAW" : "SPU_FSI_A_RAW");
        if (path && !(fsi_raw[j] = fopen(path, "wb"))) {
            for (unsigned k = 0; k < j; k++)
                if (fsi_raw[k])
                    fclose(fsi_raw[k]);
            return -1;
        }
    }
    fsi_native = read_env_number("SPU_FSI_NATIVE", 0) != 0;
    fsi_register_irq = read_env_number("SPU_FSI_REGISTER_IRQ", fsi_native) != 0;
    fsi_rate = read_env_number("SPU_FSI_RATE", fsi_native ? 16000 : 8000);
    fsi_hz = read_env_number("SPU_FSI_CLOCK_HZ", 29491200);
    fsi_threshold = read_env_number("SPU_FSI_THRESHOLD", 32);
    fsi_bit = read_env_number("SPU_FSI_IRQ_BIT", 0);
    fsi_vector = read_env_number("SPU_FSI_IRQ_VECTOR", fsi_register_irq ? 1 : 4);
    fsi_limit = read_env_number("SPU_FSI_CAPTURE_FRAMES", 0);
    mailbox_irq = read_env_number("SPU_MAILBOX_IRQ", 0);
    if (!fsi_rate || fsi_hz < fsi_rate || fsi_bit >= 24 || !fsi_vector || fsi_vector > 7 ||
        (fsi_native && (fsi_channels != 2 || fsi_threshold >= fsi_capacity / fsi_channels)))
        return -1;
    for (unsigned j = 0; j < 2; j++) {
        const char *path = getenv(j ? "SPU_FSI_B_DAC" : "SPU_FSI_A_DAC");
        if (path &&
            (fsi_threshold >= fsi_capacity / fsi_channels || !(fsi_dac[j] = fopen(path, "wb"))))
            return -1;
    }
    buf = g_byte_array_new();
    write_buf = g_byte_array_new();
    for (unsigned i = 0; i < 2; i++) {
        pthread_mutex_init(&w[i].lock, NULL);
        pthread_cond_init(&w[i].wake, NULL);
        pthread_cond_init(&w[i].done, NULL);
        if (pthread_create(&w[i].thread, NULL, worker_main, &w[i]))
            return -1;
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, instrument_tb);
    qemu_plugin_register_atexit_cb(id, shutdown_plugin, NULL);
    fprintf(stderr, "SPU: pure C plugin loaded (2 pthread workers, no Python runtime)\n");
    return 0;
}
