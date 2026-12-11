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
#include "spu_dma.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
#define GLOBAL 0xfe2ffc00u
#define CPG 0x04150000u
static const unsigned sizes[] = {0x28000, 0x38000, 0xc000}, offsets[] = {0, 0x40000, 0x80000};
static unsigned bank[4], cpg[64], global_reset, rst[2] = {1, 1}, hold[2] = {1, 1};
static uint64_t ticks, quantum = 8192, worker_quantum = 32768, cpu_default = 58982400,
                       pll_default = 117964800, pll2, old_cpu, old_spu;
static unsigned vector_start, latency = 2;
static bool failed;
static unsigned fsi_core = 1, fsi_capacity = 256, fsi_period = 0, fsi_base = 0, fsi_channels = 1;
static FILE *fsi_raw[2], *fsi_dac[2];
static unsigned fsi_rate, fsi_hz, fsi_threshold = 32, fsi_bit = 0, fsi_vector = 4;
static unsigned fsi_prefill;
static uint64_t fsi_limit, fsi_written[2], fsi_captured_silent[2];
static bool fsi_started[2];
static unsigned mailbox_irq, dma_enabled;
static bool fsi_speaker, fsi_register_irq;
static uint64_t dma_words[2];
static bool dma_fault[2];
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

static bool fsi_clocked(unsigned port)
{
    return fsi_dac[port] || (port == 0 && fsi_speaker);
}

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
    if (w[i].core) {
        if (i == fsi_core)
            for (unsigned j = 0; j < 2; j++)
                if (fsi_raw[j] || fsi_clocked(j)) {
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
        if (dma_enabled)
            fprintf(stderr, "SPU: DSP%u DMA transfers=%" PRIu64 " fault=%d\n", i, dma_words[i],
                    dma_fault[i]);
        spu_free(w[i].core);
    }
    w[i].core = NULL;
    w[i].rem = w[i].requested = 0;
}
static void start_core(unsigned i)
{
    if (!global_reset || rst[i] || hold[i] || w[i].core)
        return;
    if (bank[0] != 255 || bank[1] != 0xff00 || bank[2] != 255 || bank[3] != 0xff00) {
        fprintf(stderr, "SPU: DSP%u refused unsupported bank profile\n", i);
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
    for (unsigned a = 0xff00; a <= 0xffa9; a++)
        if (is_mapped_io(a))
            spu_set(d, SPU_IO, a,
                    read_physical_word(host_io_address(i, a), 4) >> (a == 0xff0a ? 8 : 0));
    spu_bus_latency(d, latency);
    if (vector_start)
        spu_start_pc(d, pc);
    if (mailbox_irq || dma_enabled)
        spu_irq_route(d, 16, 3);
    if (dma_enabled) {
        for (unsigned ch = 0; ch < 3; ch++)
            spu_irq_route(d, ch * 4, 3);
        dma_fault[i] = false;
        dma_words[i] = 0;
    }
    if (i == fsi_core) {
        spu_fsi_map(d, fsi_base);
        for (unsigned j = 0; j < 2; j++)
            if (fsi_raw[j] || fsi_clocked(j)) {
                spu_fsi_config(d, j, fsi_capacity, fsi_period);
                spu_fsi_frame_words(d, j, fsi_channels);
                if (fsi_clocked(j)) {
                    spu_fsi_clock(d, j, fsi_hz, fsi_rate);
                    if (fsi_register_irq)
                        spu_fsi_register_irq(d, j, fsi_threshold, j + 1);
                    else
                        spu_fsi_irq(d, j, fsi_threshold, fsi_bit, fsi_vector);
                }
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
    *spu = cpg[0x38 / 4] & 0x200 ? 0 : source[(clk >> 7) & 3] / ((clk & 63) + 1);
}
/* All workers are stopped before applying ordered effects to guest memory. */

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
            if (a < sizes[r] / 4)
                write_physical_word(base + offsets[r] + a * 4, 4, v << 8);
        } else if (e->sp == SPU_IO) {
            if (is_mapped_io(a)) {
                /* Prevent the legacy board DMA shortcut from performing the
                 * same transfer twice. The native DMA service owns CHCR. */
                if (dma_enabled && a >= 0xff80 && a <= 0xff96 && (a & 7) == 6)
                    v &= ~1u;
                write_physical_word(host_io_address(i, a), 4, v << (a == 0xff0a ? 8 : 0));
            }
        } else if (e->sp == SPU_FSI_TX) {
            if (i == fsi_core && a < 2 && fsi_raw[a]) {
                unsigned char b[3] = {v >> 16, v >> 8, v};
                if (fwrite(b, 1, 3, fsi_raw[a]) != 3) {
                    failed = true;
                    fprintf(stderr, "SPU: FSI capture write failed\n");
                }
            }
        } else if (e->sp == SPU_FSI_DAC) {
            if (i == fsi_core && a < 2 && fsi_clocked(a) &&
                (!fsi_limit || fsi_written[a] < fsi_limit * fsi_channels)) {
                unsigned char b[3] = {v >> 16, v >> 8, v};
                if (fsi_dac[a] && fwrite(b, 1, 3, fsi_dac[a]) != 3)
                    failed = true;
                /* Temporary bridge: only consumed DAC words go to the board
                 * output port, not writes into the DSP-local FIFO. */
                if (a == 0 && fsi_speaker)
                    write_physical_word(0xfe3c0024u, 4, v);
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
}
/* DMA bus transactions run on the vCPU callback after both workers stop.
 * Restrict the experimental controller to actual SDRAM/DSP RAM and SPUADR.
 * Inter-DSP GCOM transfers require a separate peripheral handshake model. */
static bool dma_ram_address(uint32_t address, unsigned *core, unsigned *space, unsigned *cell)
{
    if (address < 0xfe200000u || address >= 0xfe400000u || (address & 3))
        return false;
    unsigned offset = address & 0xfffff;
    *core = (address >> 20) & 1;
    for (unsigned r = 1; r < 3; r++) {
        if (offset >= offsets[r] && offset - offsets[r] < sizes[r]) {
            *space = r - 1;
            *cell = (offset - offsets[r]) / 4;
            return true;
        }
    }
    return false;
}

static bool dma_bus_read(void *opaque, uint32_t address, uint32_t *value)
{
    unsigned core, space, cell;
    (void)opaque;
    if (address == 0xfe2ffc28u || address == 0xfe3ffc28u) {
        *value = read_physical_word(GLOBAL + 0x28, 4);
        return !failed;
    }
    if (dma_ram_address(address, &core, &space, &cell)) {
        if (w[core].core) {
            *value = spu_get(w[core].core, space, cell) << 8;
            return true;
        }
    } else if (address < 0x0c000000u || address > 0x0cfffffcu || (address & 3)) {
        return false;
    }
    *value = read_physical_word(address, 4);
    return !failed;
}

static bool dma_bus_write(void *opaque, uint32_t address, uint32_t value)
{
    unsigned core, space, cell;
    (void)opaque;
    if (address == 0xfe2ffc28u || address == 0xfe3ffc28u)
        return value == read_physical_word(GLOBAL + 0x28, 4) && !failed;
    if (dma_ram_address(address, &core, &space, &cell)) {
        if (w[core].core)
            spu_set(w[core].core, space, cell, value >> 8);
    } else if (address < 0x0c000000u || address > 0x0cfffffcu || (address & 3)) {
        return false;
    }
    write_physical_word(address, 4, value);
    return !failed;
}

static void service_core_dma(unsigned i, unsigned cycles)
{
    static const SpuDmaBus bus = {NULL, dma_bus_read, dma_bus_write};
    Core *d = w[i].core;
    if (!dma_enabled || dma_fault[i])
        return;
    int count = spu_dma_service(d, &bus, cycles);
    if (count < 0) {
        fprintf(stderr, "SPU: DSP%u unsupported DMA configuration or bus fault\n", i);
        dma_fault[i] = true;
        return;
    }
    if (!count)
        return;
    dma_words[i] += count;
    for (unsigned ch = 0; ch < 3; ch++) {
        unsigned base = 0xff80 + 8 * ch;
        for (unsigned r = 1; r <= 6; r++) {
            if (r == 2 || r == 5)
                continue;
            uint32_t value = spu_get(d, SPU_IO, base + r);
            if (r == 6)
                value &= ~1u;
            write_physical_word(host_io_address(i, base + r), 4, value);
        }
    }
    for (unsigned r = 0xff48; r <= 0xff4c; r++) {
        if (r == 0xff49 || r == 0xff4a)
            continue;
        write_physical_word(host_io_address(i, r), 4, spu_get(d, SPU_IO, r));
    }
}

static bool core_can_run(unsigned i)
{
    Core *d = w[i].core;
    if (!d || hold[i] || rst[i] || spu_stat(d, SPU_ERROR))
        return false;
    return !spu_stat(d, SPU_STOP) ||
           (spu_stat(d, SPU_STOP) == 2 &&
            (mailbox_irq || dma_enabled ||
             (i == fsi_core && (fsi_clocked(0) || fsi_clocked(1))))) ||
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
                service_core_dma(i, jobs[i]);
                if (i == fsi_core)
                    for (unsigned j = 0; j < 2; j++)
                        if (fsi_clocked(j)) {
                            if (!fsi_started[j] && spu_fsi_stat(d, j, 0) >= fsi_prefill) {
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
    if (n != 4) {
        if (a >= 0xfe200000 && (a & 0xfffff) < 0x90000) {
            a &= ~3u;
            v = read_physical_word(a, 4);
        } else
            return;
    }
    if (a >= CPG && a < CPG + 0x100) {
        cpg[(a - CPG) / 4] = v;
        return;
    }
    unsigned i = (a >> 20) & 1, off = a & 0xfffff;
    Core *d = w[i].core;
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
    if (n > 4)
        return;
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
    pll2 = read_env_number("SPU_PLL2_HZ", 0);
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
    fsi_rate = read_env_number("SPU_FSI_RATE", 8000);
    fsi_hz = read_env_number("SPU_FSI_CLOCK_HZ", 29491200);
    fsi_threshold = read_env_number("SPU_FSI_THRESHOLD", 32);
    fsi_bit = read_env_number("SPU_FSI_IRQ_BIT", 0);
    fsi_vector = read_env_number("SPU_FSI_IRQ_VECTOR", 4);
    fsi_limit = read_env_number("SPU_FSI_CAPTURE_FRAMES", 0);
    fsi_prefill = read_env_number("SPU_FSI_PREFILL_WORDS", fsi_capacity);
    if (!fsi_prefill || fsi_prefill > fsi_capacity || fsi_prefill % fsi_channels)
        return -1;
    mailbox_irq = read_env_number("SPU_MAILBOX_IRQ", 0);
    dma_enabled = read_env_number("SPU_DMA", 0);
    fsi_speaker = read_env_number("SPU_FSI_A_SPEAKER", 0);
    fsi_register_irq = read_env_number("SPU_FSI_REGISTER_IRQ", 0);
    if (fsi_speaker && (fsi_channels > 2 || fsi_threshold >= fsi_capacity / fsi_channels))
        return -1;
    if (!fsi_rate || fsi_hz < fsi_rate || fsi_bit >= 24 || !fsi_vector || fsi_vector > 7)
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
