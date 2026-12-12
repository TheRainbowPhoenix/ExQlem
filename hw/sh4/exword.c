/*
 * Casio EX-word XD-A8500 / D6600 (SH7305 / SH730501, SH4AL-DSP big endian)
 *
 * Quick board model for running and debugging the stock firmware and
 * bare-metal SH730501 programs.  Peripheral behaviour follows clemu.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "hw/sysbus.h"
#include "hw/boards.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "elf.h"
#include "hw/qdev-properties.h"
#include "system/system.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "ui/console.h"
#include "ui/input.h"
#include "exec/cputlb.h"
#include "exec/tb-flush.h"
#include "chardev/char-fe.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "qobject/qdict.h"
#include "hw/block/flash.h"
#include "qapi/visitor.h"
#include "exword_intr.h"
#include "exword_fsmirror.h"
#include "audio/audio.h"
#include "qemu/plugin.h"

#define PCLK_HZ        33000000ULL
/* EX-word panel (rotated, 528x320 visible at GRAM y offset 40) */
#define LCD_W          528
#define LCD_H          320
#define LCD_YOFF       40
#define GRAM_H         (LCD_YOFF + LCD_H + 8)
/* fx-CP400 / ClassPad II panel: 400x640 LCD RAM, visible 320x528 at x=40 */
#define CP_GW          400
#define CP_GH          640
#define CP_VX          40
#define CP_VW          320
#define CP_VH          528
#define I2C_UNIT_NS    80
#define FSI_AUDIO_QUEUE_FRAMES 32768

#define TYPE_EXWORD_MACHINE MACHINE_TYPE_NAME("exword")
#define TYPE_CLASSPAD_MACHINE MACHINE_TYPE_NAME("classpad")
OBJECT_DECLARE_SIMPLE_TYPE(ExwordMachine, EXWORD_MACHINE)

typedef struct TmuCh {
    uint32_t tcor, tcnt;
    int tpsc;
    int64_t fixed_ns;
    bool unie, unf, running;
    int64_t last_ns;
    QEMUTimer *timer;
    int intr;
    struct ExwordMachine *m;
    int idx;
} TmuCh;

typedef enum {
    I_IDLE, I_STARTHI, I_STARTLO, I_SENDBITHI, I_SENDBITLO, I_SENDACKHI,
    I_SENDACKLO, I_SENDREQWAIT, I_SENDWAIT, I_SENDTACK, I_FRAME,
    I_RECVBITHI, I_RECVBITLO, I_RECVACKHI, I_RECVACKLO, I_RECVREQWAIT,
    I_RECVWAIT, I_STOPLO, I_STOPHI
} I2CState;

typedef struct SdCardState {
    int state, dir;          /* dir: 1 rd, 2 rd armed, 3 reg, 4 wr, 5 reg rd */
    uint32_t lba, blkcnt, err;
    uint16_t rca;
    unsigned pos, dlen;
    bool app, multi;
    uint8_t buf[512];
} SdCardState;

struct ExwordMachine {
    MachineState parent_obj;
    char *dump;
    char *rom;
    char *nor_path;          /* writable CFI NOR image (persistent) */
    uint32_t nor_mb;         /* NOR size in MiB: 32 (EX-word) or 64 (fx-CP400) */
    char *fls0_path;         /* flash storage image overlaid into the NOR */
    bool fls0_off_set;
    uint64_t fls0_off;       /* chip offset of the overlay (Fugue: 0x1A20000) */
    bool cp;                 /* classpad (fx-CP400 / ClassPad II) board profile */
    char *fsi_audiodev;
    uint64_t fsi_sample_rate;
    QEMUSoundCard fsi_card;
    SWVoiceOut *fsi_voice;
    GMutex fsi_lock;
    uint32_t *fsi_pcm;
    unsigned fsi_head, fsi_count;
    uint64_t vram_addr;      /* classpad: scan out RGB565-BE VRAM from here (0 = off) */
    int gw, gh, vx, vy, vw, vh;   /* LCD RAM size and visible window */
    bool rot;                /* EX-word: panel shown rotated 180 degrees */
    CPUSH4State *env;
    CPUState *cs;

    MemoryRegion rom_mr, ram, rsram, xram, yram, ilram, icarr, ocarr;
    MemoryRegion dsp0[3], dsp1[3];
    MemoryRegion lat[16];
    MemoryRegion io_intc, io_ext, io_tmu, io_cmt, io_i2c, io_port, io_lcd;
    MemoryRegion io_adc, io_rtct, io_dma, io_key, io_rtc, io_ccn, io_ccn_alias, io_unimp, io_unimp2;
    MemoryRegion io_cpuopm;

    /* INTC */
    uint16_t ipr[16];
    uint8_t imr[32], irq[32];

    /* TMU */
    TmuCh tmu[3];

    /* RTCT (32 kHz timers) */
    TmuCh rtct[6];

    /* CMT ch5 */
    uint16_t cmstr, cmcsr;
    uint32_t cmcnt, cmcor;
    bool cmt_running, cmt_oneshot;
    QEMUTimer *cmt_timer;

    /* I2C */
    uint8_t icic, icdr, iccl, icch, ibuf;
    int ibit;
    bool scl, sda, ice, dte, tack_ok, req_data, req_stop, req_start;
    bool req_send_in_read, rack, wr;
    I2CState istate;
    QEMUTimer *i2c_timer;
    uint8_t t_cmd; int t_byte; bool t_addr; int t_slave;
    uint8_t accel[256]; int accel_ptr;
    uint8_t tc_reg, tc_wr[256]; bool tc_trig;   /* classpad touch chip */

    /* touch */
    bool pen; int tx, ty;

    /* port */
    uint8_t port[0x200];
    bool dcx;

    /* LCD */
    uint8_t lcd_sel, lcd_idx;
    uint8_t lcd_reg[256][16];
    bool lcd_started, sam_mx, sam_my;
    int lo_x, hi_x, lo_y, hi_y, pos_x, pos_y;
    uint32_t *gram;
    QemuConsole *con;
    bool lcd_dirty;
    int lcd_frames;

    /* SCIF (serial) */
    CharBackend scif_chr, scif_dma_chr;
    QEMUTimer *scif_tx_timer;
    uint8_t scif_tx[16];
    bool scif_tx_dma[16];
    bool scif_tdfe_ack;
    bool scif_strict;
    unsigned scif_ntx;
    int64_t scif_tx_deadline;
    uint64_t scif_dma_tx_bytes;
    bool scif_dma_capture;
    uint16_t scsmr, scscr, scfsr, scfcr, sclsr;
    uint8_t scbrr;
    uint8_t scif_rx[16];
    int scif_nrx;
    bool scif_irq;
    MemoryRegion io_scif, io_ubc, io_btu;
    bool btu;

    /* USB function controller + host bridge */
    struct UsbDev *usb;
    CharBackend usb_chr;
    char *usb_chr_id;
    MemoryRegion io_usb;

    /* direct boot */
    bool have_kernel;
    uint64_t entry;

    /* FLCTL */
    uint32_t fl[0x28];
    MemoryRegion io_flctl;
    /* NAND image behind FLCTL (nand=) */
    BlockBackend *nand_blk;
    char *nand_path;
    uint64_t nand_class;        /* FLADR encoding class: 4 (other), 5, 6 */
    uint64_t nand_spb;          /* 512+16 byte sectors per erase block */
    uint64_t nand_id;           /* low 40 bits: 5 ID bytes, first in MSB */
    int nand_mode;              /* 0 idle, 1 read, 2 program */
    MemoryRegion eccu;          /* ECC unit: registers + ECCBUF, no errors */
    uint8_t *nand_m, *nand_s;   /* main/spare staging */
    size_t nand_mlen, nand_mpos, nand_slen, nand_spos;
    unsigned nand_nsec;
    int64_t nand_addr;

    /* Cmod2A, SDHI */
    uint8_t cmod[0x68];
    uint16_t sd[0x80];
    SdCardState sdc;
    BlockBackend *sd_blk;
    char *sd_path;
    char *fsmirror_dir, *fsmirror_overlay;
    bool sd_ro;
    MemoryRegion io_cmod, io_sdhi;

    /* SPU2 DMA banks */
    uint8_t spu[2][0x200];
    MemoryRegion io_spu[2];

    /* ADC */
    uint16_t adc_addr[4], adc_csr[2], adc_ust, adc_pctl, adc_shadow[2];
    bool adc_int;
    float adc_vin[4];

    /* DMAC */
    uint32_t dsar[6], ddar[6], dtcr[6], dchcr[6];
    uint16_t dmaor;
    uint32_t dsarb[4], ddarb[4], dtcrb[4];
    uint16_t dmars[3];
    MemoryRegion io_dmars;

    /* KEYSC */
    uint16_t keys[6], key_flags, key_enable, key_last[6];
    uint8_t key_latch[0x20];
    QEMUTimer *key_timer;

    /* RTC */
    uint8_t rcr1, rcr2, rcr3, rsecar, rminar, rhar, rwkar, rdayar, rmonar;
    uint16_t ryrar;
    int64_t rtc_base_us;       /* calendar epoch minus virtual elapsed time */
    uint16_t rtc_stopped[8];  /* writable BCD counters, R64CNT..RYRCNT */
    int rtc_wday_offset;
    QEMUTimer *rtc_timer, *rtc_carry_timer;

    /* CCN */
    uint8_t ccn[0x100];
    uint32_t ccr;
};

static ExwordMachine *g_m;
static int exw_trace_on = -1;
#define EXW_TRACE(mask, ...) do { \
    if (exw_trace_on < 0) { exw_trace_on = getenv("EXW_TRACE") != NULL; } \
    if (exw_trace_on) { qemu_log_mask(mask, __VA_ARGS__); } \
} while (0)

/* ------------------------------------------------------------------ */
/* INTC                                                                */
/* ------------------------------------------------------------------ */

static bool intr_masked(ExwordMachine *m, int i)
{
    const ExwIntr *t = &exw_intr_table[i];
    return m->imr[t->imr_reg] & (1 << t->imr_shift);
}

static bool intr_req(ExwordMachine *m, int i)
{
    const ExwIntr *t = &exw_intr_table[i];
    return m->irq[t->imr_reg] & (1 << t->imr_shift);
}

static int intr_prio(ExwordMachine *m, int i)
{
    const ExwIntr *t = &exw_intr_table[i];
    return (m->ipr[t->ipr_reg] >> t->ipr_shift) & 0xf;
}

static void intc_update(ExwordMachine *m)
{
    bool any = false;
    int i;

    for (i = 0; i < INTR_SH3_TMU0 && !any; i++) {
        if (!intr_masked(m, i) && intr_req(m, i) && intr_prio(m, i)) {
            any = true;
        }
    }
    if (any) {
        cpu_interrupt(m->cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(m->cs, CPU_INTERRUPT_HARD);
    }
}

static void intr_raise(ExwordMachine *m, int i)
{
    const ExwIntr *t = &exw_intr_table[i];

    m->irq[t->imr_reg] |= 1 << t->imr_shift;
    intc_update(m);
}

static void intr_ack(ExwordMachine *m, int i)
{
    const ExwIntr *t = &exw_intr_table[i];

    m->irq[t->imr_reg] &= ~(1 << t->imr_shift);
    intc_update(m);
}

static int exword_vector_cb(void *opaque, int imask, int *priority)
{
    ExwordMachine *m = opaque;
    int best = -1, bestp = 0, i;
    /* The OS parks the CPU with SR.IMASK=15 in SLEEP and relies on the RTC
     * (ALM/PRI/CUI) to wake it (clemu: "ClassPad standby workaround"). */
    bool sleepwake = (imask & 0x100) && (imask & 0xf) == 15;

    imask &= 0xf;
    for (i = 0; i < INTR_SH3_TMU0; i++) {
        int p, eff = imask, code = exw_intr_table[i].code;
        if (intr_masked(m, i) || !intr_req(m, i)) {
            continue;
        }
        p = intr_prio(m, i);
        if (sleepwake && p && (code == 0xa80 || code == 0xaa0 || code == 0xac0)) {
            eff = 0;
        }
        if (p && p > eff && p > bestp) {
            bestp = p;
            best = i;
        }
    }
    if (best < 0) {
        const ExwIntr *pri = &exw_intr_table[INTR_PRI];

        EXW_TRACE(LOG_UNIMP, "TRACE vec none imask=%d pri req=%d masked=%d prio=%d sleep=%d\n",
                  imask, !!intr_req(m, INTR_PRI), !!intr_masked(m, INTR_PRI),
                  intr_prio(m, INTR_PRI), m->env->in_sleep);
        (void)pri;
    }
    *priority = bestp;
    return best < 0 ? -1 : exw_intr_table[best].code;
}

static uint64_t intc_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned n = (off >> 2) & 0xf;

    if (off < 0x34 && size == 2 && !(off & 3)) {
        return m->ipr[n];
    }
    if (off >= 0x80 && off < 0xb8 && size == 1 && !(off & 3)) {
        return m->imr[n];
    }
    qemu_log_mask(LOG_UNIMP, "exword: intc read off=%x size=%u\n",
                  (unsigned)off, size);
    return 0;
}

static void intc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    EXW_TRACE(LOG_UNIMP, "TRACE intc w %x=%x pc=%x\n", (unsigned)off, (unsigned)v, m->env->pc);
    unsigned n = (off >> 2) & 0xf;

    if (off < 0x34 && size == 2 && !(off & 3)) {
        m->ipr[n] = v;
    } else if (off >= 0x80 && off < 0xb8 && size == 1 && !(off & 3)) {
        m->imr[n] |= v;
    } else if (off >= 0xc0 && off < 0xf8 && size == 1 && !(off & 3)) {
        m->imr[n] &= ~v;
    } else {
        qemu_log_mask(LOG_UNIMP, "exword: intc write off=%x v=%x size=%u\n",
                      (unsigned)off, (unsigned)v, size);
    }
    intc_update(m);
}

static const MemoryRegionOps intc_ops = {
    .read = intc_read, .write = intc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* external IRQ bank at 0x04140000 (pen inputs) */
static uint8_t ext_latch[0x100];

static uint64_t ext_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    if (off == 0x10 && size == 4) {
        return (uint32_t)m->ipr[12] << 16;
    }
    if (off == 0x24 && size == 1) {
        return m->irq[31];
    }
    if (off == 0x44 && size == 1) {
        return m->imr[31];
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | ext_latch[off + i];
    }
    return v;
}

static void ext_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    if (off == 0x10 && size == 4) {
        m->ipr[12] = v >> 16;
    } else if (off == 0x24 && size == 1) {
        m->irq[31] &= v;
    } else if (off == 0x44 && size == 1) {
        m->imr[31] |= v;
    } else if (off == 0x64 && size == 1) {
        m->imr[31] &= ~v;
    } else {
        for (unsigned i = 0; i < size; i++) {
            ext_latch[off + i] = v >> (8 * (size - 1 - i));
        }
    }
    intc_update(m);
}

static const MemoryRegionOps ext_ops = {
    .read = ext_read, .write = ext_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* TMU                                                                 */
/* ------------------------------------------------------------------ */

static const int tmu_div[5] = { 4, 16, 64, 256, 1024 };

static int64_t tmu_ns_per_count(TmuCh *c)
{
    if (c->fixed_ns) {
        return c->fixed_ns;
    }
    int d = tmu_div[c->tpsc < 5 ? c->tpsc : 3];
    return (int64_t)d * 1000000000LL / (int64_t)PCLK_HZ;
}

static void tmu_resched(TmuCh *c);

static void tmu_sync(TmuCh *c)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t npc = tmu_ns_per_count(c);
    uint64_t n;

    if (!c->running) {
        c->last_ns = now;
        return;
    }
    n = (now - c->last_ns) / npc;
    c->last_ns += n * npc;
    if (n <= c->tcnt) {
        c->tcnt -= n;
        return;
    }
    n -= (uint64_t)c->tcnt + 1;
    c->unf = true;
    if (c->unie) {
        intr_raise(c->m, c->intr);
    }
    c->tcnt = c->tcor - (uint32_t)(n % ((uint64_t)c->tcor + 1));
}

static void tmu_resched(TmuCh *c)
{
    if (c->running) {
        int64_t npc = tmu_ns_per_count(c);
        timer_mod(c->timer, c->last_ns + ((int64_t)c->tcnt + 1) * npc);
    } else {
        timer_del(c->timer);
    }
}

static void tmu_cb(void *opaque)
{
    TmuCh *c = opaque;
    tmu_sync(c);
    tmu_resched(c);
}

static void tmu_start(TmuCh *c, bool on)
{
    tmu_sync(c);
    if (on && !c->running) {
        c->running = true;
        c->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    } else if (!on) {
        c->running = false;
    }
    tmu_resched(c);
}

static uint64_t tmu_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    int ch;
    TmuCh *c;

    if (off == 4) {
        return m->tmu[0].running | (m->tmu[1].running << 1) |
               (m->tmu[2].running << 2);
    }
    if (off < 8 || off >= 0x2c) {
        return 0;
    }
    ch = (off - 8) / 12;
    c = &m->tmu[ch];
    tmu_sync(c);
    switch ((off - 8) % 12) {
    case 0: return c->tcor;
    case 4: return c->tcnt;
    case 8: return c->tpsc | (c->unie << 5) | (c->unf << 8);
    }
    return 0;
}

static void tmu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    EXW_TRACE(LOG_UNIMP, "TRACE tmu w %x=%x pc=%x\n", (unsigned)off, (unsigned)v, m->env->pc);
    int ch;
    TmuCh *c;

    if (off == 4) {
        tmu_start(&m->tmu[0], v & 1);
        tmu_start(&m->tmu[1], v & 2);
        if (m->have_kernel) {
            tmu_start(&m->tmu[2], v & 4);
        } else if (!m->tmu[2].running) {
            tmu_start(&m->tmu[2], true);   /* stock OS compatibility */
        }
        return;
    }
    if (off < 8 || off >= 0x2c) {
        return;
    }
    ch = (off - 8) / 12;
    c = &m->tmu[ch];
    tmu_sync(c);
    switch ((off - 8) % 12) {
    case 0:
        c->tcor = v;
        break;
    case 4:
        c->tcnt = v;
        c->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        break;
    case 8:
        if (!(v & 0x100)) {
            c->unf = false;
            intr_ack(m, c->intr);
        }
        c->tpsc = v & 7;
        c->unie = v & 0x20;
        if (c->unie && !m->have_kernel) {
            /* Stock OS compatibility only. Bare-metal drivers explicitly
             * configure priorities, callbacks and TSTR before starting. */
            const ExwIntr *t = &exw_intr_table[c->intr];
            m->imr[t->imr_reg] &= ~(1 << t->imr_shift);
            if (!c->running) {
                c->running = true;
                c->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
            intc_update(m);
        }
        /* The interrupt is level-sensitive to UNIE && UNF, not latched
         * forever when UNIE is cleared with UNF still set. */
        if (c->unie && c->unf) {
            intr_raise(m, c->intr);
        } else {
            intr_ack(m, c->intr);
        }
        break;
    }
    tmu_resched(c);
}

static const MemoryRegionOps tmu_ops = {
    .read = tmu_read, .write = tmu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* CMT channel 5                                                       */
/* ------------------------------------------------------------------ */

#define CMT_NS 30517LL

static void cmt_cb(void *opaque)
{
    ExwordMachine *m = opaque;
    bool cmr2 = ((m->cmcsr >> 4) & 3) == 2;
    bool cmm = m->cmcsr & 0x80;

    if (!(m->cmstr & 0x20) || !m->cmt_running) {
        m->cmt_running = false;
        return;
    }
    if (m->cmt_oneshot) {
        m->cmt_oneshot = false;
        m->cmcnt = 0;
        m->cmcsr |= 0x8000;
        if (cmr2) {
            intr_raise(m, INTR_CMT);
        }
        if (m->cmcor == UINT32_MAX) {
            m->cmcsr |= 0x4000;
        }
    } else {
        m->cmcnt++;
        if (m->cmcnt != m->cmcor) {
            timer_mod(m->cmt_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CMT_NS);
            return;
        }
        m->cmcnt = 0;
        m->cmcsr |= 0x8000;
        if (cmr2) {
            intr_raise(m, INTR_CMT);
        }
        if (m->cmcor == UINT32_MAX) {
            m->cmcsr |= 0x4000;
        }
    }
    if (cmm) {
        timer_mod(m->cmt_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CMT_NS);
    } else {
        m->cmt_running = false;
    }
}

static uint64_t cmt_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    switch (off) {
    case 0x00: return m->cmstr;
    case 0x60: return m->cmcsr;
    case 0x64: return m->cmcnt;
    case 0x68: return m->cmcor;
    }
    return 0;
}

static void cmt_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    EXW_TRACE(LOG_UNIMP, "TRACE cmt w %x=%x pc=%x\n", (unsigned)off, (unsigned)v, m->env->pc);
    switch (off) {
    case 0x00:
        m->cmstr = v;
        if ((v & 0x20) && !m->cmt_running) {
            m->cmt_running = true;
            timer_mod(m->cmt_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CMT_NS);
        }
        break;
    case 0x60: {
        bool oldf = m->cmcsr & 0x8000;
        if (!(v & 0x8000)) {
            intr_ack(m, INTR_CMT);
        }
        if (!m->cmt_running && oldf && !(v & 0x8000) && !(v & 0x80)) {
            timer_mod(m->cmt_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CMT_NS);
        }
        m->cmcsr = v;
        break;
    }
    case 0x64:
        m->cmcnt = v;
        m->cmt_oneshot = true;
        break;
    case 0x68:
        m->cmcor = v;
        break;
    }
}

static const MemoryRegionOps cmt_ops = {
    .read = cmt_read, .write = cmt_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Touch panel converter + I2C master                                  */
/* ------------------------------------------------------------------ */

static uint16_t touch_sample(ExwordMachine *m)
{
    uint32_t raw = 0;

    switch (m->t_cmd & 0xf4) {
    case 0xc4: raw = 0x7e + (uint32_t)m->tx * 0x689 / 256; break;
    case 0xd4: raw = 0xe9 + (uint32_t)m->ty * 0xb17 / 256; break;
    }
    return MIN(raw, 0xfffu) << 4;
}

static void slave_start(ExwordMachine *m)
{
    m->t_addr = true;
    m->t_byte = 0;
    m->t_slave = 0;
}

static bool slave_write(ExwordMachine *m, uint8_t v)
{
    if (m->t_addr) {
        m->t_addr = false;
        m->t_byte = 0;
        if (m->cp && (v & 0xfe) == 0x80) {
            m->t_slave = 3;
            return true;
        }
        if (!m->cp && (v & 0xfe) == 0x90) {
            m->t_slave = 1;
            return true;
        }
        if ((v & 0xfe) == 0x02) {
            m->t_slave = 2;
            return true;
        }
        m->t_slave = 0;
        return false;
    }
    if (m->t_slave == 3) {
        /* ClassPad touch chip: first byte selects a register, further
         * bytes are stored (verify-write echo, as clemu). 0xa8 = convert */
        if (m->t_byte == 0) {
            m->tc_reg = v;
            if (v == 0xa8) {
                m->tc_trig = true;
            } else if (v != 0x68) {
                m->tc_trig = false;
            }
        } else {
            m->tc_wr[m->tc_reg] = v;
        }
        m->t_byte++;
    } else if (m->t_slave == 1) {
        m->t_cmd = v;
        m->t_byte = 0;
    } else if (m->t_slave == 2) {
        m->accel_ptr = v;
    }
    return m->t_slave != 0;
}

/* x/y regs of the ClassPad touch chip: clemu calibration */
static uint16_t cp_touch_raw(ExwordMachine *m, bool y)
{
    int v = y ? m->ty * 0x660 / 0x100 + 0x104 : m->tx * 0x9e5 / 0x100 + 0x1b8;

    return (uint16_t)(v << 4);
}

static uint8_t slave_read(ExwordMachine *m)
{
    if (m->t_slave == 3) {
        int idx = m->t_byte++;

        if (m->tc_reg == 0x84) {
            uint16_t w[8] = { cp_touch_raw(m, false), cp_touch_raw(m, true),
                              m->pen ? 0x100 : 0, 0, 0, 0, 0, 0 };

            return idx < 16 ? (w[idx / 2] >> ((idx & 1) ? 0 : 8)) & 0xff : 0;
        }
        if (m->tc_reg == 0x68) {
            return 0x42 | (m->pen ? 1 : 0);
        }
        return m->tc_wr[m->tc_reg];
    }
    if (m->t_slave == 1) {
        uint8_t r = (touch_sample(m) >> (m->t_byte % 2 ? 0 : 8)) & 0xff;
        m->t_byte++;
        return r;
    }
    if (m->t_slave == 2) {
        return m->accel[m->accel_ptr++ & 0xff];
    }
    return 0xff;
}

static void i2c_sched(ExwordMachine *m, int ticks)
{
    timer_mod(m->i2c_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)MAX(ticks, 1) * I2C_UNIT_NS);
}

static void i2c_reset(ExwordMachine *m)
{
    m->icic = m->icdr = m->iccl = m->icch = 0;
    m->scl = m->sda = true;
    m->ice = m->dte = m->tack_ok = false;
    m->req_data = m->req_stop = m->req_start = m->req_send_in_read = false;
    m->rack = m->wr = false;
    m->ibuf = 0;
    m->istate = I_IDLE;
    timer_del(m->i2c_timer);
    intr_ack(m, INTR_DTEI);
    intr_ack(m, INTR_WAITI);
    intr_ack(m, INTR_TACKI);
    intr_ack(m, INTR_ALI);
}

#define ICIC_DTEE  1
#define ICIC_WAITE 2

static void i2c_cb(void *opaque)
{
    ExwordMachine *m = opaque;
    bool waite = m->icic & ICIC_WAITE, dtee = m->icic & ICIC_DTEE;

    switch (m->istate) {
    case I_IDLE:
        break;
    case I_STARTHI:
        m->sda = false;
        m->req_data = m->req_start = false;
        i2c_sched(m, m->icch);
        m->istate = I_STARTLO;
        break;
    case I_STARTLO:
        m->scl = m->sda = false;
        slave_start(m);
        i2c_sched(m, m->iccl);
        m->istate = I_FRAME;
        break;
    case I_SENDBITHI:
        m->scl = true;
        m->sda = (m->ibuf >> m->ibit) & 1;
        i2c_sched(m, m->icch);
        m->istate = I_SENDBITLO;
        break;
    case I_SENDBITLO:
        m->scl = false;
        i2c_sched(m, m->iccl);
        if (m->ibit == 0) {
            m->istate = waite ? I_SENDREQWAIT : I_SENDACKHI;
        } else {
            m->ibit--;
            m->istate = I_SENDBITHI;
        }
        break;
    case I_SENDACKHI:
        m->scl = true;
        m->sda = !slave_write(m, m->ibuf);
        m->tack_ok = true;
        if (m->sda) {
            m->tack_ok = false;
            intr_raise(m, INTR_TACKI);
        }
        i2c_sched(m, m->icch);
        m->istate = I_SENDACKLO;
        break;
    case I_SENDACKLO:
        m->scl = false;
        if (m->sda && !m->tack_ok) {
            m->istate = I_SENDTACK;
        } else {
            m->tack_ok = true;
            i2c_sched(m, 1);
            m->istate = I_FRAME;
        }
        break;
    case I_SENDREQWAIT:
        m->scl = m->sda = false;
        intr_raise(m, INTR_WAITI);
        m->istate = I_SENDWAIT;
        break;
    case I_SENDWAIT:
    case I_SENDTACK:
    case I_RECVWAIT:
        break;
    case I_FRAME:
        /* STOP wins over dummy ICDR writes made while polling BUSY.
         * Otherwise those writes can keep the bus busy indefinitely. */
        if (m->req_stop) {
            m->req_stop = m->req_data = m->req_send_in_read = false;
            i2c_sched(m, 1);
            m->istate = I_STOPLO;
        } else if (m->req_data && (m->wr || m->req_send_in_read)) {
            i2c_sched(m, 1);
            m->ibuf = m->icdr;
            m->req_data = m->req_send_in_read = false;
            if (dtee) {
                m->dte = true;
                intr_raise(m, INTR_DTEI);
            }
            m->ibit = 7;
            m->istate = I_SENDBITHI;
        } else if (m->req_start) {
            m->req_start = false;
            i2c_sched(m, 1);
            m->istate = I_STARTHI;
        } else if (!m->wr) {
            i2c_sched(m, 1);
            m->ibit = 7;
            m->istate = I_RECVBITHI;
        } else {
            if (dtee) {
                m->dte = true;
                intr_raise(m, INTR_DTEI);
            }
        }
        break;
    case I_RECVBITHI:
        if (m->ibit == 7) {
            m->ibuf = slave_read(m);
        }
        m->scl = true;
        m->sda = (m->ibuf >> m->ibit) & 1;
        i2c_sched(m, m->icch);
        m->istate = I_RECVBITLO;
        break;
    case I_RECVBITLO:
        m->scl = false;
        i2c_sched(m, m->iccl);
        if (m->ibit == 0) {
            m->istate = waite ? I_RECVREQWAIT : I_RECVACKHI;
        } else {
            m->ibit--;
            m->istate = I_RECVBITHI;
        }
        break;
    case I_RECVREQWAIT:
        m->scl = m->sda = false;
        intr_raise(m, INTR_WAITI);
        m->istate = I_RECVWAIT;
        break;
    case I_RECVACKHI:
        m->scl = true;
        m->sda = m->rack;
        i2c_sched(m, m->icch);
        m->istate = I_RECVACKLO;
        break;
    case I_RECVACKLO:
        m->scl = false;
        m->icdr = m->ibuf;
        if (dtee) {
            m->dte = true;
            intr_raise(m, INTR_DTEI);
        }
        i2c_sched(m, m->iccl);
        /* Complete the last receive byte before STOP, without entering
         * FRAME (which can start an unwanted additional receive). */
        if (m->req_stop) {
            m->req_stop = m->req_data = m->req_send_in_read = false;
            m->istate = I_STOPLO;
        } else {
            m->istate = I_FRAME;
        }
        break;
    case I_STOPLO:
        m->scl = true;
        m->sda = false;
        m->req_data = m->req_stop = false;
        i2c_sched(m, m->icch);
        m->istate = I_STOPHI;
        break;
    case I_STOPHI:
        m->scl = m->sda = true;
        m->istate = I_IDLE;
        break;
    }
}

static uint64_t i2c_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint8_t v;

    switch (off) {
    case 0x00:
        if (!m->wr) {
            m->dte = false;
            intr_ack(m, INTR_DTEI);
        }
        if (!m->wr && m->istate == I_FRAME && !m->req_stop &&
            !m->rack) {
            m->istate = I_RECVBITHI;
            m->ibit = 7;
            i2c_sched(m, 1);
        }
        return m->icdr;
    case 0x04:
        return (m->ice << 7) | (m->rack << 6) | (m->wr << 4) | 1;
    case 0x08:
        v = (m->scl << 7) | (m->sda << 6) | ((m->istate != I_IDLE) << 4) |
            ((m->istate == I_SENDTACK) << 2) |
            ((m->istate == I_SENDWAIT || m->istate == I_RECVWAIT) << 1) |
            m->dte;
        return v;
    case 0x0c: return m->icic;
    case 0x10: return m->iccl;
    case 0x14: return m->icch;
    }
    return 0;
}

static void i2c_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    switch (off) {
    case 0x00:
        /* The ClassPad driver reads/writes ICDR while waiting for STOP.
         * These are not new transactions and must not cancel the STOP. */
        if (m->req_stop || m->istate == I_STOPLO ||
            m->istate == I_STOPHI) {
            break;
        }
        m->icdr = v;
        m->dte = false;
        m->req_data = true;
        m->req_send_in_read = !m->wr;
        if (m->istate == I_FRAME) {
            m->ibuf = m->icdr;
            m->ibit = 7;
            m->istate = I_SENDBITHI;
            m->req_data = m->req_send_in_read = false;
            i2c_sched(m, 1);
            intr_ack(m, INTR_DTEI);
        }
        break;
    case 0x04: {
        bool ice = v & 0x80, trs = v & 0x10, bbsy = v & 4, scp = v & 1;

        m->rack = v & 0x40;
        if (!ice) {
            i2c_reset(m);
            break;
        }
        m->ice = true;
        if (trs != m->wr) {
            m->dte = false;
            intr_ack(m, INTR_DTEI);
            m->wr = trs;
            if (!m->wr && m->req_data) {
                m->req_send_in_read = true;
            }
        }
        if (!scp) {
            m->dte = false;
            intr_ack(m, INTR_DTEI);
            if (bbsy) {
                if (m->istate != I_IDLE) {
                    m->req_stop = false;
                    m->req_start = true;
                } else {
                    m->istate = I_STARTHI;
                    i2c_sched(m, 1);
                }
            } else if (m->istate != I_IDLE) {
                m->req_stop = true;
                m->req_start = false;
            }
        }
        break;
    }
    case 0x08:
        if (m->istate == I_SENDWAIT && !(v & 2)) {
            intr_ack(m, INTR_WAITI);
            m->istate = I_SENDACKHI;
            i2c_sched(m, 1);
        } else if (m->istate == I_RECVWAIT && !(v & 2)) {
            intr_ack(m, INTR_WAITI);
            m->istate = I_RECVACKHI;
            i2c_sched(m, 1);
        } else if (m->istate == I_SENDTACK && !(v & 4)) {
            intr_ack(m, INTR_TACKI);
            m->istate = I_FRAME;
            i2c_sched(m, 1);
        }
        break;
    case 0x0c: m->icic = v; break;
    case 0x10: m->iccl = v; break;
    case 0x14: m->icch = v; break;
    }
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read, .write = i2c_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 1,
};

/* ------------------------------------------------------------------ */
/* GPIO ports                                                          */
/* ------------------------------------------------------------------ */

static bool exword_vbus(ExwordMachine *m);

static uint8_t port_read8(ExwordMachine *m, unsigned o)
{
    uint8_t latch = m->port[o];

    if (!((o >= 0x120 && o < 0x140) || (o >= 0x160 && o < 0x166))) {
        return 0;
    }
    if (m->cp) {
        bool vb = exword_vbus(m);

        switch (o) {
        case 0x12e: return (latch & ~0x10) | (vb ? 0 : 0x10);  /* PH4 */
        case 0x13a: return (latch & ~0x01) | (vb ? 0 : 0x01);  /* PQ0 */
        case 0x13c: return (m->dcx << 4) | ((!m->pen) << 5);
        case 0x162: return (latch & ~0x02) | (vb ? 0 : 0x02);  /* PU1 */
        }
        return latch;
    }
    switch (o) {
    case 0x122:
        return m->nand_blk ? latch | 8 : latch;        /* PB3: NAND R/B# */
    case 0x12e: return latch | 0x10;                   /* PH4: no cable */
    case 0x134: return (latch & ~7) | 4 | (m->pen ? 0 : 1) | 2;
    case 0x13a: return latch | 1;
    case 0x13c: return (m->dcx << 4) | ((!m->pen) << 5);
    case 0x162: return latch | 2;
    }
    return latch;
}

static uint64_t port_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | port_read8(m, off + i);
    }
    return v;
}

static void port_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    for (unsigned i = 0; i < size; i++) {
        unsigned o = off + i;
        uint8_t b = v >> (8 * (size - 1 - i));
        if ((o >= 0x120 && o < 0x140) || (o >= 0x160 && o < 0x166)) {
            m->port[o] = b;
            if (o == 0x13c) {
                m->dcx = b & 0x10;
            }
        }
    }
}

static const MemoryRegionOps port_ops = {
    .read = port_read, .write = port_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* LCD (R61523 style, 16-bit bus)                                      */
/* ------------------------------------------------------------------ */

static uint32_t rgb565(uint16_t v)
{
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;

    return 0xff000000 | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) |
           (b << 3 | b >> 2);
}

static void lcd_start_window(ExwordMachine *m)
{
    uint8_t *sca = m->lcd_reg[0x2a], *spa = m->lcd_reg[0x2b];
    uint8_t sam = m->lcd_reg[0x36][0];

    m->sam_my = sam & 0x20;
    m->sam_mx = sam & 0x40;
    m->lo_x = ((sca[0] & 3) << 8) | sca[1];
    m->hi_x = (((sca[2] & 3) << 8) | sca[3]) + 1;
    m->lo_y = ((spa[0] & 3) << 8) | spa[1];
    m->hi_y = (((spa[2] & 3) << 8) | spa[3]) + 1;
    /* mirror_address_window: the EX-word panel is mounted rotated */
    if (m->rot && m->sam_mx && m->hi_x <= m->gw) {
        int lo = m->gw - m->hi_x, hi = m->gw - m->lo_x;
        m->lo_x = lo;
        m->hi_x = hi;
    }
    if (m->rot && m->sam_my && m->lo_y >= m->vy && m->hi_y <= m->vy + m->vh) {
        int end = m->vy + m->vh;
        int lo = end - (m->hi_y - m->vy), hi = end - (m->lo_y - m->vy);
        m->lo_y = lo;
        m->hi_y = hi;
    }
    m->pos_x = m->sam_mx ? m->hi_x - 1 : m->lo_x;
    m->pos_y = m->sam_my ? m->hi_y - 1 : m->lo_y;
    m->lcd_started = true;
}

static void lcd_fb_write(ExwordMachine *m, uint16_t v)
{
    int sx, sy;
    bool inner_done = false;

    if (!m->lcd_started) {
        lcd_start_window(m);
    }
    if (m->pos_x >= 0 && m->pos_x < m->gw && m->pos_y >= 0 &&
        m->pos_y < m->gh) {
        m->gram[m->pos_y * m->gw + m->pos_x] = rgb565(v);
    }
    sx = m->sam_mx ? -1 : 1;
    sy = m->sam_my ? -1 : 1;
    m->pos_x += sx;
    if (m->pos_x < m->lo_x || m->pos_x >= m->hi_x) {
        inner_done = true;
    }
    if (inner_done) {
        m->pos_x = m->sam_mx ? m->hi_x - 1 : m->lo_x;
        m->pos_y += sy;
        if (m->pos_y < m->lo_y || m->pos_y >= m->hi_y) {
            m->lcd_started = false;
            m->lcd_sel = 0;
            m->lcd_frames++;
        }
    }
    m->lcd_dirty = true;
}

static int lcd_reglen(int sel)
{
    switch (sel) {
    case 0x2a: case 0x2b: return 4;
    case 0x35: case 0x36: case 0x3a: return 1;
    case 0x44: return 2;
    }
    return 0;
}

static void lcd_bus_write(ExwordMachine *m, uint16_t v)
{
    if (m->dcx) {
        if (m->lcd_sel == 0x2c) {
            lcd_fb_write(m, v);
        } else if (m->lcd_idx < 16) {
            m->lcd_reg[m->lcd_sel][m->lcd_idx++] = v;
            if (lcd_reglen(m->lcd_sel) &&
                m->lcd_idx >= lcd_reglen(m->lcd_sel)) {
                m->lcd_sel = 0;
                m->lcd_idx = 0;
            }
        }
    } else {
        if (v == 0x2c) {
            m->lcd_started = false;
        }
        m->lcd_sel = v & 0xff;
        m->lcd_idx = 0;
    }
}

static uint64_t lcd_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint8_t v = 0;

    if (!m->dcx && m->lcd_idx < 16) {
        v = m->lcd_reg[m->lcd_sel][m->lcd_idx++];
    }
    return v;
}

static void lcd_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    switch (size) {
    case 2:
        lcd_bus_write(m, v);
        break;
    case 4:
        lcd_bus_write(m, v >> 16);
        lcd_bus_write(m, v);
        break;
    case 1:
        qemu_log_mask(LOG_GUEST_ERROR, "exword: byte write to LCD\n");
        break;
    }
}

static const MemoryRegionOps lcd_ops = {
    .read = lcd_read,
    .write = lcd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    /* DMAC 16/32-byte bursts arrive as 8-byte stores: split them */
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.max_access_size = 4,
};

/* display console: the EX-word panel is shown rotated 180 degrees like clemu
 * screenshots; the ClassPad panel is shown upright. With vram= the ClassPad
 * console scans out an RGB565 big-endian framebuffer straight from RAM. */
static void exword_gfx_update(void *opaque)
{
    ExwordMachine *m = opaque;
    DisplaySurface *ds = qemu_console_surface(m->con);
    uint32_t *dst;
    int x, y, w = m->vw, h = m->vh;

    if (!m->vram_addr && !m->lcd_dirty && surface_width(ds) == w) {
        return;
    }
    if (surface_width(ds) != w || surface_height(ds) != h) {
        qemu_console_resize(m->con, w, h);
        ds = qemu_console_surface(m->con);
    }
    dst = surface_data(ds);
    if (m->vram_addr) {
        uint8_t *row = g_malloc(w * 2);

        for (y = 0; y < h; y++) {
            address_space_read(&address_space_memory,
                               m->vram_addr + (hwaddr)y * w * 2,
                               MEMTXATTRS_UNSPECIFIED, row, w * 2);
            for (x = 0; x < w; x++) {
                dst[y * w + x] = rgb565(lduw_be_p(row + 2 * x));
            }
        }
        g_free(row);
    } else {
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                uint32_t px = m->gram[(y + m->vy) * m->gw + x + m->vx];

                if (m->rot) {
                    dst[(h - 1 - y) * w + (w - 1 - x)] = px;
                } else {
                    dst[y * w + x] = px;
                }
            }
        }
    }
    m->lcd_dirty = false;
    dpy_gfx_update(m->con, 0, 0, w, h);
}

static void exword_gfx_invalidate(void *opaque)
{
    ExwordMachine *m = opaque;
    m->lcd_dirty = true;
}

static const GraphicHwOps exword_gfx_ops = {
    .invalidate = exword_gfx_invalidate,
    .gfx_update = exword_gfx_update,
};

/* host keyboard -> ClassPad KIU matrix (rows/cols as in clemu key_to_kiu) */
static void cp_key_event(ExwordMachine *m, int q, bool down)
{
    static const struct { int q; uint8_t row, col; } map[] = {
        { Q_KEY_CODE_CTRL, 5, 7 }, { Q_KEY_CODE_LEFT, 3, 6 },
        { Q_KEY_CODE_UP, 4, 7 }, { Q_KEY_CODE_RIGHT, 3, 7 },
        { Q_KEY_CODE_BACKSPACE, 2, 7 }, { Q_KEY_CODE_SHIFT, 1, 7 },
        { Q_KEY_CODE_DOWN, 4, 6 }, { Q_KEY_CODE_END, 0, 1 },
        { Q_KEY_CODE_R, 6, 7 }, { Q_KEY_CODE_X, 6, 6 },
        { Q_KEY_CODE_Y, 5, 6 }, { Q_KEY_CODE_Z, 3, 5 },
        { Q_KEY_CODE_W, 2, 6 }, { Q_KEY_CODE_SLASH, 1, 6 },
        { Q_KEY_CODE_KP_DIVIDE, 1, 6 }, { Q_KEY_CODE_BRACKET_LEFT, 6, 5 },
        { Q_KEY_CODE_7, 5, 5 }, { Q_KEY_CODE_KP_7, 5, 5 },
        { Q_KEY_CODE_8, 4, 5 }, { Q_KEY_CODE_KP_8, 4, 5 },
        { Q_KEY_CODE_9, 2, 5 }, { Q_KEY_CODE_KP_9, 2, 5 },
        { Q_KEY_CODE_KP_MULTIPLY, 1, 5 }, { Q_KEY_CODE_BRACKET_RIGHT, 6, 4 },
        { Q_KEY_CODE_4, 5, 4 }, { Q_KEY_CODE_KP_4, 5, 4 },
        { Q_KEY_CODE_5, 4, 4 }, { Q_KEY_CODE_KP_5, 4, 4 },
        { Q_KEY_CODE_6, 2, 4 }, { Q_KEY_CODE_KP_6, 2, 4 },
        { Q_KEY_CODE_MINUS, 1, 4 }, { Q_KEY_CODE_KP_SUBTRACT, 1, 4 },
        { Q_KEY_CODE_COMMA, 6, 3 }, { Q_KEY_CODE_1, 5, 3 },
        { Q_KEY_CODE_KP_1, 5, 3 }, { Q_KEY_CODE_2, 4, 3 },
        { Q_KEY_CODE_KP_2, 4, 3 }, { Q_KEY_CODE_3, 2, 3 },
        { Q_KEY_CODE_KP_3, 2, 3 }, { Q_KEY_CODE_KP_ADD, 1, 3 },
        { Q_KEY_CODE_EQUAL, 1, 3 }, { Q_KEY_CODE_0, 5, 2 },
        { Q_KEY_CODE_KP_0, 5, 2 }, { Q_KEY_CODE_DOT, 4, 2 },
        { Q_KEY_CODE_KP_DECIMAL, 4, 2 }, { Q_KEY_CODE_E, 2, 2 },
        { Q_KEY_CODE_RET, 1, 2 }, { Q_KEY_CODE_KP_ENTER, 1, 2 },
    };

    if (!m->cp) {
        return;
    }
    for (size_t i = 0; i < G_N_ELEMENTS(map); i++) {
        if (map[i].q == q) {
            uint16_t bit = 1 << (map[i].col + (map[i].row & 1) * 8);

            if (down) {
                m->keys[map[i].row / 2] |= bit;
            } else {
                m->keys[map[i].row / 2] &= ~bit;
            }
            return;
        }
    }
}

/*
 * EX-word keyboard: KIU (row, column) from the ROM key table at 80138aa8
 * (positions as in clemu's exword_keys.py).  Home = power, Esc = back,
 * Return = confirm, F9..F12 = history/zoom/jump/audio, Insert = symbol.
 */
static void ex_key_event(ExwordMachine *m, int q, bool down)
{
    static const struct {
        int q;
        uint8_t row, col;
    } map[] = {
        {Q_KEY_CODE_HOME, 0, 0},   {Q_KEY_CODE_F1, 1, 1},        {Q_KEY_CODE_F2, 1, 2},
        {Q_KEY_CODE_F3, 1, 3},     {Q_KEY_CODE_F4, 1, 4},        {Q_KEY_CODE_F5, 1, 5},
        {Q_KEY_CODE_F6, 2, 1},     {Q_KEY_CODE_F7, 1, 6},        {Q_KEY_CODE_F8, 1, 7},
        {Q_KEY_CODE_Q, 3, 1},      {Q_KEY_CODE_W, 3, 2},         {Q_KEY_CODE_E, 4, 1},
        {Q_KEY_CODE_R, 5, 1},      {Q_KEY_CODE_T, 5, 2},         {Q_KEY_CODE_Y, 7, 4},
        {Q_KEY_CODE_U, 6, 1},      {Q_KEY_CODE_I, 6, 2},         {Q_KEY_CODE_O, 7, 1},
        {Q_KEY_CODE_P, 8, 1},      {Q_KEY_CODE_A, 3, 3},         {Q_KEY_CODE_S, 4, 2},
        {Q_KEY_CODE_D, 4, 3},      {Q_KEY_CODE_F, 5, 3},         {Q_KEY_CODE_G, 7, 5},
        {Q_KEY_CODE_H, 6, 5},      {Q_KEY_CODE_J, 6, 3},         {Q_KEY_CODE_K, 7, 2},
        {Q_KEY_CODE_L, 8, 2},      {Q_KEY_CODE_Z, 3, 5},         {Q_KEY_CODE_X, 4, 4},
        {Q_KEY_CODE_C, 5, 4},      {Q_KEY_CODE_V, 5, 5},         {Q_KEY_CODE_B, 5, 7},
        {Q_KEY_CODE_N, 6, 4},      {Q_KEY_CODE_M, 7, 3},         {Q_KEY_CODE_SHIFT, 3, 4},
        {Q_KEY_CODE_F9, 3, 6},     {Q_KEY_CODE_PGUP, 3, 7},      {Q_KEY_CODE_PGDN, 4, 7},
        {Q_KEY_CODE_ESC, 5, 6},    {Q_KEY_CODE_F10, 4, 5},       {Q_KEY_CODE_F11, 4, 6},
        {Q_KEY_CODE_INSERT, 8, 3}, {Q_KEY_CODE_BACKSPACE, 8, 4}, {Q_KEY_CODE_F12, 8, 5},
        {Q_KEY_CODE_UP, 7, 6},     {Q_KEY_CODE_LEFT, 7, 7},      {Q_KEY_CODE_RET, 6, 6},
        {Q_KEY_CODE_DOWN, 6, 7},   {Q_KEY_CODE_RIGHT, 8, 7},
    };

    for (size_t i = 0; i < G_N_ELEMENTS(map); i++) {
        if (map[i].q == q) {
            uint16_t bit = 1 << (map[i].col + (map[i].row & 1) * 8);

            if (down) {
                m->keys[map[i].row / 2] |= bit;
            } else {
                m->keys[map[i].row / 2] &= ~bit;
            }
            return;
        }
    }
}

/* absolute pointer -> touch panel */
static void exword_input_event(DeviceState *dev, QemuConsole *src,
                               InputEvent *evt)
{
    ExwordMachine *m = g_m;
    InputMoveEvent *mv;
    InputBtnEvent *btn;

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY:
        if (evt->u.key.data->key->type == KEY_VALUE_KIND_QCODE) {
            (m->cp ? cp_key_event : ex_key_event)(m, evt->u.key.data->key->u.qcode.data,
                                                  evt->u.key.data->down);
        }
        break;
    case INPUT_EVENT_KIND_ABS:
        mv = evt->u.abs.data;
        if (mv->axis == INPUT_AXIS_X) {
            /* the EX-word console shows GRAM rotated 180 degrees: undo that */
            m->tx = m->rot ? m->vw - 1 - mv->value * m->vw / 0x8000
                           : mv->value * m->vw / 0x8000;
        } else if (mv->axis == INPUT_AXIS_Y) {
            m->ty = m->rot ? m->vh - 1 - mv->value * m->vh / 0x8000
                           : mv->value * m->vh / 0x8000;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        btn = evt->u.btn.data;
        if (btn->button == INPUT_BUTTON_LEFT) {
            m->pen = btn->down;
        }
        break;
    default:
        break;
    }
}

static void exword_input_sync(DeviceState *dev)
{
}

static const QemuInputHandler exword_input = {
    .name = "exword touch",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_KEY,
    .event = exword_input_event,
    .sync = exword_input_sync,
};









/* ------------------------------------------------------------------ */
/* FLCTL (NAND controller, register latches only; no NAND attached)    */
/* ------------------------------------------------------------------ */

static uint32_t fl_mask(unsigned idx)
{
    switch (idx) {
    case 0x00: return 0x7fffffff;
    case 0x01: return 0xff3fffff;
    case 0x05: return 0x00ffffff;
    case 0x06: return 0x1f1f1f1f;
    case 0x25: return 0x03ff0007;
    case 0x26: return 0x03ffffff;
    case 0x27: return 0x00030007;
    }
    return 0xffffffff;
}

#define NAND_SSZ 528

static void dma_irq(ExwordMachine *m, int ch);
static bool nand_dma(ExwordMachine *m, int ch);

static int64_t nand_size(ExwordMachine *m)
{
    return m->nand_blk ? blk_getlength(m->nand_blk) : 0;
}

static void nand_update_cnt(ExwordMachine *m)
{
    unsigned a = 0, b = 0;

    if (m->nand_mode == 1) {
        a = (m->nand_mlen - m->nand_mpos) / 4;
        b = (m->nand_slen - m->nand_spos) / 4;
    } else if (m->nand_mode == 2) {
        a = (m->nand_nsec * 512 - m->nand_mlen) / 4;
        b = (m->nand_nsec * 16 - m->nand_slen) / 4;
    }
    a = MIN(a, 32);
    b = MIN(b, 4);
    m->fl[5] = (m->fl[5] & 0xffff) | (a << 16) | (b << 24);
}

static void nand_done(ExwordMachine *m)
{
    m->fl[0x2c / 4] |= 2;
    m->fl[0x18 / 4] &= ~0xf180u;
}

/* In CY443, sector-access commands (8004cb2e/8004c5d4) set
 * FLADR directly to the logical 512-byte sector. Command-access
 * (8004c6ea) uses the NAND row/column and FLADR2 at +0x3c.
 * Erase (8004d004) puts the page number, without a column, in FLADR. */
static unsigned nand_page_shift(ExwordMachine *m)
{
    switch (m->nand_class) {
    case 10: return 5;
    case 6: case 7: case 8: return 4;
    case 5: case 9: return 3;
    default: return 2;
    }
}

static uint64_t nand_row(ExwordMachine *m)
{
    return (m->fl[3] >> 16) | ((uint64_t)(m->fl[0x3c / 4] & 0xff) << 16);
}

/* Raw command access is initially supported for the 528-byte interleaved
 * geometry. The class-10 on-chip-ECC format uses 16 KiB + 64 bytes instead. */
static unsigned nand_raw_stride(ExwordMachine *m)
{
    return m->nand_class == 5 || m->nand_class == 8 || m->nand_class == 9 ?
           0x21b : NAND_SSZ;
}

static uint64_t nand_sector(ExwordMachine *m, bool command)
{
    if (!command) {
        return m->fl[3];
    }
    return (nand_row(m) << nand_page_shift(m)) +
           (m->fl[3] & 0xffff) / nand_raw_stride(m);
}

static void nand_start(ExwordMachine *m)
{
    uint32_t cdr = m->fl[2], dcr = m->fl[1];
    uint8_t c1 = cdr & 0xff, c2 = (cdr >> 8) & 0xff;
    bool command = (dcr & 0x04000000) != 0;
    uint64_t sec = nand_sector(m, command);
    int64_t addr = sec * NAND_SSZ;
    unsigned n = dcr & 0xff;
    int64_t size = nand_size(m);
    unsigned i;

    g_free(m->nand_m);
    g_free(m->nand_s);
    m->nand_m = m->nand_s = NULL;
    m->nand_mode = 0;
    m->nand_mlen = m->nand_mpos = m->nand_slen = m->nand_spos = 0;
    if (!n && (c1 == 0x00 || c1 == 0x80)) {
        n = (m->fl[5] & 0xffff) / 0x220; /* command access: FLDTCNTR */
    }
    EXW_TRACE(LOG_UNIMP, "TRACE nand cmd=%02x/%02x dcr=%x adr=%x/%x n=%u\n",
              c1, c2, dcr, m->fl[3], m->fl[0x3c / 4], n);
    m->fl[0x20 / 4] = 0;

    if (c1 == 0x90 && (m->fl[0] & 0x10)) { /* CE1: nothing fitted */
        m->fl[4] = 0;
        m->nand_mode = 1;
        m->nand_m = g_malloc0(8);
        m->nand_s = g_malloc0(1);
        m->nand_mlen = 8;
    } else if (c1 == 0x90) {
        /* The direct ID command (8004dc0c/8004dc9a) consumes bytes from
         * FLDATAR least significant first; FIFO ID reads are big-endian.
         * The factory probe toggles FLNANDON to check the fifth ID byte. */
        uint8_t id5 = m->nand_id & 0xff;
        m->nand_mode = 1;
        m->nand_m = g_malloc0(8);
        stq_be_p(m->nand_m, (uint64_t)m->nand_id << 24);
        m->fl[4] = ldl_le_p(m->nand_m);
        if ((m->nand_id >> 32) != 0x98 || ((m->nand_id >> 24) & 0xff) != 0xd7) {
            id5 = (id5 & 0x7f) | ((m->fl[0x9c / 4] & 1) ? 0x80 : 0);
        }
        m->fl[0x20 / 4] = (uint32_t)id5 << 24;
        m->nand_s = g_malloc0(1);
        m->nand_mlen = 8;
    } else if (c1 == 0x70) {
        m->fl[4] = 0xe0e0e0e0;                        /* seen on a real A8500 */
    } else if (c1 == 0x00 && c2 == 0x30) {
        n = MIN(n, 0x80);
        m->nand_mode = 1;
        m->nand_m = g_malloc0(n * 512 + 1);
        m->nand_s = g_malloc0(n * 16 + 1);
        for (i = 0; i < n; i++) {
            uint8_t buf[NAND_SSZ];

            memset(buf, 0xff, sizeof(buf));
            if (addr + (int64_t)(i + 1) * NAND_SSZ <= size) {
                blk_pread(m->nand_blk, addr + (int64_t)i * NAND_SSZ,
                          NAND_SSZ, buf, 0);
            }
            memcpy(m->nand_m + i * 512, buf, 512);
            memcpy(m->nand_s + i * 16, buf + 512, 16);
        }
        m->nand_mlen = n * 512;
        m->nand_slen = n * 16;
    } else if (c1 == 0x80 && c2 == 0x10) {
        n = MIN(n, 0x80);
        m->nand_mode = 2;
        m->nand_nsec = n;
        m->nand_addr = addr;
        m->nand_m = g_malloc0(n * 512 + 4);
        m->nand_s = g_malloc0(n * 16 + 4);
        nand_update_cnt(m);
        m->fl[0x2c / 4] &= ~2u;    /* completes when all data is in */
        return;
    } else if (c1 == 0x60 && c2 == 0xd0) {
        uint64_t bsz = m->nand_spb * NAND_SSZ;
        uint64_t erase_sec = (uint64_t)m->fl[3] << nand_page_shift(m);
        int64_t b0 = (erase_sec / m->nand_spb) * bsz;
        uint8_t *ff = g_malloc(bsz);

        memset(ff, 0xff, bsz);
        if (b0 + (int64_t)bsz <= size) {
            blk_pwrite(m->nand_blk, b0, bsz, ff, 0);
        }
        g_free(ff);
    }
    nand_update_cnt(m);
    nand_done(m);
}

static void nand_prog_commit(ExwordMachine *m)
{
    unsigned i;

    for (i = 0; i < m->nand_nsec; i++) {
        uint8_t old[NAND_SSZ], neu[NAND_SSZ];
        int64_t a = m->nand_addr + (int64_t)i * NAND_SSZ;
        unsigned j;

        if (a + NAND_SSZ > nand_size(m)) {
            continue;
        }
        blk_pread(m->nand_blk, a, NAND_SSZ, old, 0);
        memcpy(neu, m->nand_m + i * 512, 512);
        memcpy(neu + 512, m->nand_s + i * 16, 16);
        for (j = 0; j < NAND_SSZ; j++) {
            neu[j] &= old[j];            /* NAND can only clear bits */
        }
        blk_pwrite(m->nand_blk, a, NAND_SSZ, neu, 0);
    }
    m->nand_mode = 0;
    nand_update_cnt(m);
    nand_done(m);
}

static uint32_t nand_fifo_read(ExwordMachine *m, bool spare)
{
    uint8_t *b = spare ? m->nand_s : m->nand_m;
    size_t *pos = spare ? &m->nand_spos : &m->nand_mpos;
    size_t len = spare ? m->nand_slen : m->nand_mlen;
    uint32_t v = 0;

    if (m->nand_mode == 1 && *pos + 4 <= len) {
        v = ldl_be_p(b + *pos);
        *pos += 4;
    }
    nand_update_cnt(m);
    return v;
}

static void nand_fifo_write(ExwordMachine *m, bool spare, uint32_t v)
{
    uint8_t *b = spare ? m->nand_s : m->nand_m;
    size_t *len = spare ? &m->nand_slen : &m->nand_mlen;
    size_t cap = m->nand_nsec * (spare ? 16 : 512);

    if (m->nand_mode != 2 || *len + 4 > cap) {
        return;
    }
    stl_be_p(b + *len, v);
    *len += 4;
    nand_update_cnt(m);
    if (m->nand_mlen == m->nand_nsec * 512u &&
        m->nand_slen == m->nand_nsec * 16u) {
        nand_prog_commit(m);
    }
}

static uint64_t fl_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned idx = off / 4;

    /* FLDTFIFO/FLECFIFO (CPU, +24/+28) and FLDTFIFO2/FLECFIFO2 (DMA, +50/+60) */
    if (m->nand_blk && (off == 0x24 || off == 0x28 || off == 0x50 || off == 0x60)) {
        return nand_fifo_read(m, off == 0x28 || off == 0x60);
    }
    if (idx >= 0x28) {
        return 0;
    }
    if (size == 4 || idx == 0x2c / 4) {
        return m->fl[idx];   /* FLTRCR is an 8-bit register */
    }
    if ((off & 3) + size > 4) {
        return 0;
    }
    return (m->fl[idx] >> (8 * (4 - (off & 3) - size))) &
           ((1u << (8 * size)) - 1);
}

static void fl_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned idx = off / 4;

    EXW_TRACE(LOG_UNIMP, "TRACE flctl w %x=%x pc=%x\n", (unsigned)off,
                  (unsigned)v, m->env->pc);
    if (m->nand_blk && (off == 0x24 || off == 0x28 || off == 0x50 || off == 0x60)) {
        nand_fifo_write(m, off == 0x28 || off == 0x60, v);
        return;
    }
    if (idx >= 0x28) {
        return;
    }
    if (idx == 0x2c / 4) {
        /* FLTRCR: TRSTRT completes instantly, TREND is write-0-to-clear */
        uint32_t trend = (m->fl[idx] & 2) & (uint32_t)v;

        m->fl[idx] = (v & ~3u) | trend;
        if (v & 1) {
            if (m->nand_blk) {
                m->fl[idx] &= ~2u;
                nand_start(m);
                for (int ch = 0; ch < 6; ch++) {
                    nand_dma(m, ch);
                }
            } else {
                m->fl[idx] |= 2;
                /* no NAND attached: R/B# never goes ready -> busy timeout */
                m->fl[0x18 / 4] |= 0x1100;
            }
        }
    } else if (size == 4) {
        m->fl[idx] = v & fl_mask(idx);
    } else if ((off & 3) + size <= 4) {
        unsigned sh = 8 * (4 - (off & 3) - size);
        uint32_t mk = ((1u << (8 * size)) - 1) << sh;
        m->fl[idx] = ((m->fl[idx] & ~mk) | ((v << sh) & mk)) & fl_mask(idx);
    }
}

/*
 * CY443 sets up DMAC0 at FLDTFIFO2 (+0x50) and DMAC1 at FLECFIFO2
 * (+0x60), each in 16-byte bursts. Main and spare are independent
 * streams; both channels must reach TE before the ROM leaves its poll.
 * PIO and DMA consume the same staging cursors.
 */
static int nand_dma_fifo(uint32_t addr)
{
    if (addr == 0x04cc0024 || (addr >= 0x04cc0050 && addr < 0x04cc0060)) {
        return 0;
    }
    if (addr == 0x04cc0028 || (addr >= 0x04cc0060 && addr < 0x04cc0070)) {
        return 1;
    }
    return -1;
}

static bool nand_dma(ExwordMachine *m, int ch)
{
    uint32_t chcr = m->dchcr[ch];
    int src = nand_dma_fifo(m->dsar[ch] & 0x1fffffff);
    int dst = nand_dma_fifo(m->ddar[ch] & 0x1fffffff);
    bool rd = src >= 0;
    int fifo = rd ? src : dst;
    int ts = ((chcr >> 20) & 3) << 2 | ((chcr >> 3) & 3);
    int mode = (chcr >> (rd ? 14 : 12)) & 3;
    unsigned unit;
    uint8_t *buf;
    size_t *pos, end;
    uint32_t *addr;

    if (fifo < 0) {
        return false;
    }
    if (!m->nand_blk || (src >= 0 && dst >= 0) ||
        !(chcr & 1) || (chcr & 2) || !(m->dmaor & 1) ||
        (m->dmaor & 6) || !m->dtcr[ch] ||
        m->nand_mode != (rd ? 1 : 2)) {
        return true;
    }
    switch (ts) {
    case 0: unit = 1; break;
    case 1: unit = 2; break;
    case 2: unit = 4; break;
    case 3: case 11: unit = 16; break;
    case 4: case 12: unit = 32; break;
    case 7: unit = 8; break;
    default: return true;
    }
    buf = fifo ? m->nand_s : m->nand_m;
    if (rd) {
        pos = fifo ? &m->nand_spos : &m->nand_mpos;
        end = fifo ? m->nand_slen : m->nand_mlen;
        addr = &m->ddar[ch];
    } else {
        pos = fifo ? &m->nand_slen : &m->nand_mlen;
        end = m->nand_nsec * (fifo ? 16u : 512u);
        addr = &m->dsar[ch];
    }
    while (m->dtcr[ch] && *pos <= end && unit <= end - *pos) {
        MemTxResult ret;
        if (rd) {
            ret = address_space_write(&address_space_memory, *addr,
                                      MEMTXATTRS_UNSPECIFIED, buf + *pos, unit);
        } else {
            ret = address_space_read(&address_space_memory, *addr,
                                     MEMTXATTRS_UNSPECIFIED, buf + *pos, unit);
        }
        if (ret != MEMTX_OK) {
            m->dmaor |= 4; /* address error */
            break;
        }
        *pos += unit;
        if (mode == 1) {
            *addr += unit;
        } else if (mode == 2) {
            *addr -= unit;
        }
        m->dtcr[ch]--;
    }
    nand_update_cnt(m);
    if (!m->dtcr[ch]) {
        m->dchcr[ch] |= 2;
        dma_irq(m, ch);
    }
    EXW_TRACE(LOG_UNIMP, "TRACE nand dma ch=%d %s %s pos=%zu/%zu remaining=%u\n",
              ch, rd ? "read" : "write", fifo ? "spare" : "main",
              *pos, end, m->dtcr[ch]);
    if (!rd && m->nand_mlen == m->nand_nsec * 512u &&
        m->nand_slen == m->nand_nsec * 16u) {
        nand_prog_commit(m);
    }
    return true;
}

static const MemoryRegionOps fl_ops = {
    .read = fl_read, .write = fl_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Cmod2A character expansion                                          */
/* ------------------------------------------------------------------ */

static uint32_t cmod_get(ExwordMachine *m, int off)
{
    return ldl_be_p(m->cmod + off);
}

static void cmod_expand(ExwordMachine *m)
{
    AddressSpace *as = &address_space_memory;
    uint32_t control = cmod_get(m, 0), color_reg = cmod_get(m, 4);
    int width = (cmod_get(m, 0xc) >> 16) & 0x3ff, height = cmod_get(m, 0xc) & 0x1ff;
    int pitch = (cmod_get(m, 0x1c) >> 16) & 0x3ff;
    hwaddr src = cmod_get(m, 8) & 0x1fffffff, dst = cmod_get(m, 0x14) & 0x1fffffff;
    int stride = (width + 7) / 8, rot = (control >> 8) & 3;
    int ow = (rot & 1) ? height : width, oh = (rot & 1) ? width : height;
    uint16_t color = ((color_reg >> 5) & 0xf800) | ((color_reg >> 3) & 0x7e0) |
                     (color_reg & 31);
    uint8_t *bitmap;
    uint8_t *row;

    if (!width || !height || !pitch) {
        return;
    }
    if (((color_reg >> 24) & 3) != 2 || ((control & 0x30) != 0 && (control & 0x30) != 0x20)) {
        qemu_log_mask(LOG_UNIMP, "exword: Cmod2A mode unsupported ctl=%x col=%x\n", control, color_reg);
    }
    bitmap = g_malloc0(stride * height);
    row = g_malloc(ow * 2);
    address_space_read(as, src, MEMTXATTRS_UNSPECIFIED, bitmap, stride * height);
    for (int r = 0; r < oh; r++) {
        hwaddr a = dst + (hwaddr)r * pitch * 2;

        address_space_read(as, a, MEMTXATTRS_UNSPECIFIED, row, ow * 2);
        for (int c = 0; c < ow; c++) {
            int x, y;

            switch (rot) {
            case 0: x = c; y = r; break;
            case 1: x = r; y = height - c - 1; break;
            case 2: x = width - c - 1; y = height - r - 1; break;
            default: x = width - r - 1; y = c; break;
            }
            if (bitmap[y * stride + x / 8] & (0x80 >> (x & 7))) {
                stw_be_p(row + c * 2, color);
            }
        }
        address_space_write(as, a, MEMTXATTRS_UNSPECIFIED, row, ow * 2);
    }
    g_free(bitmap);
    g_free(row);
}

static uint64_t cmod_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | m->cmod[off + i];
    }
    return v;
}

static void cmod_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    for (unsigned i = 0; i < size; i++) {
        m->cmod[off + i] = v >> (8 * (size - 1 - i));
    }
    if (off == 0 && (v & 1)) {
        cmod_expand(m);
        stl_be_p(m->cmod, (v & ~1u) | 0x01000000);
    } else if ((off == 0x28 || off == 0x64) && (v & 1)) {
        qemu_log_mask(LOG_UNIMP, "exword: Cmod2A DMA/layer op not implemented\n");
    }
}

static const MemoryRegionOps cmod_ops = {
    .read = cmod_read, .write = cmod_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* SDHI (Renesas/TMIO register map) + a minimal SDHC card on a raw     */
/* image.  Programmed-I/O only (BUF at +0x30, byte order b0<<8|b1),   */
/* which is what the stock firmware does.  The card image comes from   */
/* "-drive if=sd,format=raw,file=..." or the machine option sd=<file>. */
/* ------------------------------------------------------------------ */

enum { SDC_IDLE, SDC_READY, SDC_IDENT, SDC_STBY, SDC_TRAN, SDC_DATA, SDC_RCV, SDC_PRG };
enum { SDR_NONE, SDR_R1, SDR_R1B, SDR_R2, SDR_R3, SDR_R6, SDR_R7, SDR_BAD };

#define SD_INFO1_RESPEND   0x0001
#define SD_INFO1_ACCEND    0x0004
#define SD_INFO1_PRESENT   0x0020
#define SD_INFO1_NOWP      0x0080
#define SD_INFO2_CMDTMO    0x0040
#define SD_INFO2_BRE       0x0100
#define SD_INFO2_BWE       0x0200
#define SD_INFO2_BASE      0x2080

static uint64_t sd_card_blocks(ExwordMachine *m)
{
    int64_t len = m->sd_blk ? blk_getlength(m->sd_blk) : 0;

    return len > 0 ? (uint64_t)len / 512 : 0;
}

static void sd_put32(uint8_t *p, uint32_t v) { stl_be_p(p, v); }

static uint32_t sd_card_status(ExwordMachine *m)
{
    return (m->sdc.state << 9) | (1u << 8) | (m->sdc.app ? 1u << 5 : 0) |
           m->sdc.err;
}

static void sd_make_csd(ExwordMachine *m, uint8_t *c)
{
    uint64_t cs = sd_card_blocks(m) / 1024;

    if (cs < 1) {
        cs = 1;
    }
    cs -= 1;
    memset(c, 0, 16);
    c[0] = 0x40;                    /* CSD v2 */
    c[1] = 0x0e; c[2] = 0x00; c[3] = 0x32;
    c[4] = 0x5b; c[5] = 0x59;       /* CCC, READ_BL_LEN=9 */
    c[7] = (cs >> 16) & 0x3f; c[8] = cs >> 8; c[9] = cs;
    c[10] = 0x7f; c[11] = 0x80;     /* ERASE_BLK_EN, SECTOR_SIZE */
    c[12] = 0x0a; c[13] = 0x40;     /* WR_BL_LEN=9 */
    c[15] = 1;
}

static void sd_make_cid(uint8_t *c)
{
    memset(c, 0, 16);
    c[0] = 0x00; c[1] = 'E'; c[2] = 'X'; memcpy(c + 3, "EXSD0", 5);
    c[8] = 0x10; sd_put32(c + 9, 0xe3a00001); c[13] = 0x01; c[14] = 0x24;
    c[15] = 1;
}

/* Fill the SDHI response registers (words, low half first) */
static void sd_set_resp48(ExwordMachine *m, uint32_t v)
{
    memset(&m->sd[6], 0, 16);
    m->sd[6] = v & 0xffff;
    m->sd[7] = v >> 16;
}

static void sd_set_resp136(ExwordMachine *m, const uint8_t *r16)
{
    uint8_t raw[16] = { 0 };
    int i;

    memcpy(raw + 1, r16, 15);       /* drop the CRC byte, right-align */
    for (i = 0; i < 4; i++) {       /* raw word i -> RSP regs 0x0c+4*(3-i) */
        uint32_t w = ldl_be_p(raw + 4 * i);
        int reg = 6 + 2 * (3 - i);

        m->sd[reg] = w & 0xffff;
        m->sd[reg + 1] = w >> 16;
    }
}

static void sd_data_start_read(ExwordMachine *m)
{
    uint8_t *b = m->sdc.buf;

    if (m->sdc.blkcnt == 0 || (m->sd_blk &&
        blk_pread(m->sd_blk, (int64_t)m->sdc.lba * 512, 512, b, 0) < 0)) {
        memset(b, 0xff, 512);
    }
    m->sdc.pos = 0;
    m->sdc.dir = 1;
    m->sd[0x1e / 2] |= SD_INFO2_BRE;
}

static void sd_data_finish(ExwordMachine *m)
{
    m->sdc.dir = 0;
    m->sdc.state = SDC_TRAN;
    m->sd[0x1e / 2] &= ~(SD_INFO2_BRE | SD_INFO2_BWE);
    m->sd[0x1c / 2] |= SD_INFO1_ACCEND;
}

/* execute a card command; returns the response kind, fills *resp */
static int sd_card_cmd(ExwordMachine *m, unsigned idx, uint32_t arg,
                       uint32_t *resp, uint8_t *r136)
{
    SdCardState *c = &m->sdc;
    bool app = c->app;
    uint64_t nb = sd_card_blocks(m);

    c->app = false;
    c->err = 0;
    if (!m->sd_blk) {
        return SDR_BAD;             /* no card: timeout */
    }
    *resp = 0;
    if (app) {
        switch (idx) {
        case 6:  *resp = sd_card_status(m); return SDR_R1;
        case 13: case 22: case 51:
            memset(c->buf, 0, 512);
            if (idx == 51) {        /* SCR: v2, 1/4-bit */
                c->buf[0] = 0x02; c->buf[1] = 0x35; c->buf[2] = 0x80;
            }
            c->dlen = idx == 13 ? 64 : (idx == 51 ? 8 : 4);
            c->pos = 0; c->dir = 3; c->state = SDC_DATA;
            *resp = sd_card_status(m);
            return SDR_R1;
        case 23: case 42:
            *resp = sd_card_status(m); return SDR_R1;
        case 41:
            if (c->state == SDC_IDLE) {
                c->state = SDC_READY;
            }
            *resp = 0xc0ff8000;     /* ready, CCS, 2.7-3.6V */
            return SDR_R3;
        default: break;
        }
    }
    switch (idx) {
    case 0:  c->state = SDC_IDLE; c->rca = 0; return SDR_NONE;
    case 8:  *resp = arg & 0xfff; return SDR_R7;
    case 55: c->app = true; *resp = sd_card_status(m); return SDR_R1;
    case 2:  c->state = SDC_IDENT; sd_make_cid(r136); return SDR_R2;
    case 3:  c->rca = 0x1234;
             *resp = (c->rca << 16) | 0x0500;   /* state: ident, ready */
             c->state = SDC_STBY;
             return SDR_R6;
    case 7:  c->state = (arg >> 16) == c->rca ? SDC_TRAN : SDC_STBY;
             *resp = sd_card_status(m); return SDR_R1B;
    case 9:  sd_make_csd(m, r136); return SDR_R2;
    case 10: sd_make_cid(r136); return SDR_R2;
    case 12: c->dir = 0; c->blkcnt = 0; c->state = SDC_TRAN;
             m->sd[0x1e / 2] &= ~(SD_INFO2_BRE | SD_INFO2_BWE);
             *resp = sd_card_status(m); return SDR_R1B;
    case 13: *resp = sd_card_status(m); return SDR_R1;
    case 16: *resp = sd_card_status(m); return SDR_R1;
    case 17: case 18:
        if (arg >= nb) { c->err = 1u << 31; }
        c->lba = arg; c->state = SDC_DATA;
        c->blkcnt = idx == 17 ? 1 : 0xffffffff;
        c->multi = idx == 18;
        *resp = sd_card_status(m);
        c->dir = 2;                 /* armed; SDHI starts the transfer */
        return SDR_R1;
    case 24: case 25:
        if (arg >= nb) { c->err = 1u << 31; }
        c->lba = arg; c->state = SDC_RCV;
        c->blkcnt = idx == 24 ? 1 : 0xffffffff;
        c->multi = idx == 25;
        *resp = sd_card_status(m);
        c->dir = 4;
        return SDR_R1;
    case 32: case 33: case 38: case 23:
        *resp = sd_card_status(m); return idx == 38 ? SDR_R1B : SDR_R1;
    case 6: case 59: *resp = sd_card_status(m); return SDR_R1;
    default:
        c->err = 1u << 22;          /* ILLEGAL_COMMAND */
        *resp = sd_card_status(m);
        return SDR_R1;
    }
}

static void sd_reset(ExwordMachine *m)
{
    bool card = m->sd_blk != NULL;

    memset(m->sd, 0, sizeof(m->sd));
    memset(&m->sdc, 0, sizeof(m->sdc));
    m->sd[0x1c / 2] = card ? (SD_INFO1_PRESENT | SD_INFO1_NOWP) : 0;
    m->sd[0x1e / 2] = SD_INFO2_BASE;
    m->sd[0x20 / 2] = 0xffff;
    m->sd[0x22 / 2] = 0xffff;
    m->sd[0x26 / 2] = 512;
    m->sd[0x28 / 2] = 0x40e0;
    m->sd[0xe0 / 2] = 1;
    m->sd[0xe2 / 2] = 0x490c;
}

static void sd_command(ExwordMachine *m, uint16_t v)
{
    unsigned idx = v & 0x3f;
    uint32_t arg = m->sd[2] | ((uint32_t)m->sd[3] << 16), resp = 0;
    uint8_t r136[16];
    int kind;

    m->sd[0] = v;
    EXW_TRACE(LOG_UNIMP, "TRACE sd cmd %02x (raw %04x) arg %08x pc=%x\n", idx, v, arg, m->env->pc);
    if (v & 0x40) {                 /* ACMD: CMD55 with the card's RCA first */
        kind = sd_card_cmd(m, 55, (uint32_t)m->sdc.rca << 16, &resp, r136);
        if (kind == SDR_BAD) {
            goto timeout;
        }
    }
    kind = sd_card_cmd(m, idx, arg, &resp, r136);
    if (kind == SDR_BAD) {
        goto timeout;
    }
    switch (kind) {
    case SDR_R2:
        sd_set_resp136(m, r136);
        break;
    case SDR_NONE:
        memset(&m->sd[6], 0, 16);
        break;
    default:
        sd_set_resp48(m, resp);
        break;
    }
    m->sd[0x1c / 2] |= SD_INFO1_RESPEND;
    m->sd[0x1e / 2] &= ~0x7f;

    if (m->sdc.dir == 2 || m->sdc.dir == 4) {
        /* the host programmed SECCNT for multi-block transfers */
        if (m->sdc.multi) {
            m->sdc.blkcnt = m->sd[0x0a / 2] ? m->sd[0x0a / 2] : 0xffff;
        }
        if (m->sdc.dir == 2) {
            sd_data_start_read(m);
        } else {
            m->sdc.pos = 0;
            m->sd[0x1e / 2] |= SD_INFO2_BWE;
        }
    } else if (m->sdc.dir == 3) {
        m->sdc.dir = 5;             /* short register read (SCR/SD status) */
        m->sd[0x1e / 2] |= SD_INFO2_BRE;
    }
    return;
timeout:
    memset(&m->sd[6], 0, 16);
    m->sd[0x1e / 2] = (m->sd[0x1e / 2] & ~0x7f) | SD_INFO2_CMDTMO;
    m->sd[0x1c / 2] |= SD_INFO1_RESPEND;
    m->sdc.dir = 0;
}

static uint16_t sd_buf_read(ExwordMachine *m)
{
    SdCardState *c = &m->sdc;
    uint16_t v;

    if (c->dir != 1 && c->dir != 5) {
        return 0;
    }
    v = (c->buf[c->pos] << 8) | c->buf[c->pos + 1];
    c->pos += 2;
    if (c->dir == 5) {
        if (c->pos >= c->dlen) {
            c->dir = 0;
            c->state = SDC_TRAN;
            m->sd[0x1c / 2] |= SD_INFO1_ACCEND;
        }
        return v;
    }
    if (c->pos >= 512) {
        c->lba++;
        if (--c->blkcnt == 0 || !c->multi) {
            sd_data_finish(m);
            /* STOP.SEC_ENABLE: the host expects the auto CMD12 */
        } else {
            sd_data_start_read(m);
        }
    }
    return v;
}

static void sd_buf_write(ExwordMachine *m, uint16_t v)
{
    SdCardState *c = &m->sdc;

    if (c->dir != 4) {
        return;
    }
    c->buf[c->pos] = v >> 8;
    c->buf[c->pos + 1] = v;
    c->pos += 2;
    if (c->pos >= 512) {
        if (m->sd_blk && !m->sd_ro) {
            blk_pwrite(m->sd_blk, (int64_t)c->lba * 512, 512, c->buf, 0);
        }
        c->pos = 0;
        c->lba++;
        if (--c->blkcnt == 0 || !c->multi) {
            m->sd[0x1e / 2] &= ~SD_INFO2_BWE;
            sd_data_finish(m);
            c->dir = 0;
        } else {
            m->sd[0x1e / 2] |= SD_INFO2_BWE;     /* next block's buffer is free */
        }
    }
}

static uint64_t sd_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;

    if ((off & 0xfe) == 0x30) {
        return sd_buf_read(m);
    }
    return m->sd[(off & 0xfe) / 2];
}

static void sd_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned i = (off & 0xfe) / 2;

    v &= 0xffff;
    if ((off & 0xfe) == 0x30) {
        sd_buf_write(m, v);
    } else if (off == 0x1c) {
        /* INFO1: write 0 to clear the event bits, card/WP bits are status */
        uint16_t ev = SD_INFO1_RESPEND | SD_INFO1_ACCEND | 0x08 | 0x10;

        m->sd[i] = (m->sd[i] & ~ev) | (m->sd[i] & ev & v);
    } else if (off == 0x1e) {
        uint16_t ev = 0x7f | SD_INFO2_BRE | SD_INFO2_BWE;

        m->sd[i] = (m->sd[i] & ~ev) | (m->sd[i] & ev & v);
    } else if (off == 0) {
        sd_command(m, v);
    } else if (off == 0xe0 && !(v & 1)) {
        sd_reset(m);
    } else if (off == 0xe0) {
        m->sd[i] = v;
    } else {
        m->sd[i] = v;
    }
}

static const MemoryRegionOps sd_ops = {
    .read = sd_read, .write = sd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* SPU2 register banks + firmware download DMA                         */
/* ------------------------------------------------------------------ */

static uint32_t spu_ld(uint8_t *b)
{
    return ldl_be_p(b);
}

static uint64_t spu_read(void *opaque, hwaddr off, unsigned size)
{
    uint8_t *bank = opaque;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | bank[off + i];
    }
    return v;
}

static void spu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    uint8_t *bank = opaque;

    for (unsigned i = 0; i < size; i++) {
        bank[off + i] = v >> (8 * (size - 1 - i));
    }
    if (off >= 0x100 && off < 0x160 && ((off - 0x100) % 0x20) == 0x18 &&
        (v & 1)) {
        int ch = (off - 0x100) / 0x20;
        uint8_t *reg = bank + 0x100 + ch * 0x20;
        uint32_t src = spu_ld(reg + 4), dst = spu_ld(reg + 12);
        uint32_t count = spu_ld(reg + 16) * 4;

        if (count <= 0x100000) {
            uint8_t *buf = g_malloc(count);
            address_space_read(&address_space_memory, src,
                               MEMTXATTRS_UNSPECIFIED, buf, count);
            address_space_write(&address_space_memory, dst,
                                MEMTXATTRS_UNSPECIFIED, buf, count);
            g_free(buf);
            stl_be_p(reg + 4, src + count);
            stl_be_p(reg + 12, dst + count);
            stl_be_p(reg + 16, 0);
            stl_be_p(bank + 0x20, spu_ld(bank + 0x20) | (1u << ch));
        }
    }
}

static const MemoryRegionOps spu_ops = {
    .read = spu_read, .write = spu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* ADC                                                                 */
/* ------------------------------------------------------------------ */

#define ADC_ADST 0x2000
#define ADC_ADIE 0x4000
#define ADC_ADF  0x8000

static void adc_update_int(ExwordMachine *m)
{
    bool want = ((m->adc_csr[0] & ADC_ADF) && (m->adc_csr[0] & ADC_ADIE)) ||
                ((m->adc_csr[1] & ADC_ADF) && (m->adc_csr[1] & ADC_ADIE));

    if (want != m->adc_int) {
        m->adc_int = want;
        if (want) {
            intr_raise(m, INTR_ADC);
        } else {
            intr_ack(m, INTR_ADC);
        }
    }
}

static void adc_convert(ExwordMachine *m, int first, int last)
{
    unsigned unit = (m->adc_ust & 0x8000) ? 1 : 0;

    for (int ch = first; ch <= last; ch++) {
        float v = m->adc_vin[ch & 3];
        int code = (int)(v / 3.3f * 1024.0f + 0.5f);
        code = code < 0 ? 0 : code > 1023 ? 1023 : code;
        m->adc_addr[ch & 3] = code << 6;
    }
    /* The synchronous conversion is complete; firmware polls ADST. */
    m->adc_csr[unit] &= ~ADC_ADST;
    m->adc_csr[unit] |= ADC_ADF;
    adc_update_int(m);
}

static void adc_write_csr(ExwordMachine *m, int unit, uint16_t value)
{
    uint16_t mask = unit ? 0x63ff : 0x70f3;
    uint16_t old = m->adc_csr[unit], next = old;
    bool was_adst = old & ADC_ADST;
    bool selected = ((m->adc_ust & 0x8000) != 0) == (unit != 0);

    if (!(value & 0x8000) && (m->adc_shadow[unit] & 0x8000)) {
        next &= ~ADC_ADF;
    }
    next = (next & ~mask) | (value & mask);
    m->adc_csr[unit] = next;
    if (!selected) {
        return;
    }
    if (!was_adst && (next & ADC_ADST)) {
        int ch = next & 0xf;
        if (unit && (next & 0xc0) == 0xc0) {
            adc_convert(m, 0, 3);
        } else if (!unit && (next & 0x10)) {
            adc_convert(m, 0, ch);
        } else {
            adc_convert(m, ch, ch);
        }
    } else {
        adc_update_int(m);
    }
}

static uint64_t adc_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;

    switch (off) {
    case 0x0: case 0x2: case 0x4: case 0x6: return m->adc_addr[off / 2];
    case 0x8: m->adc_shadow[0] = m->adc_csr[0]; return m->adc_csr[0];
    case 0xa: m->adc_shadow[1] = m->adc_csr[1]; return m->adc_csr[1];
    case 0xc: return m->adc_ust;
    case 0xe: return m->adc_pctl;
    }
    return 0;
}

static void adc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    switch (off) {
    case 0x8: adc_write_csr(m, 0, v); break;
    case 0xa: adc_write_csr(m, 1, v); break;
    case 0xc:
        m->adc_ust = v & 0x8001;
        if (v & 1) {
            m->adc_csr[0] = m->adc_csr[1] = 0;
            m->adc_pctl = 0;
        }
        adc_update_int(m);
        break;
    case 0xe: m->adc_pctl = v & 0xf0ff; break;
    }
}

static const MemoryRegionOps adc_ops = {
    .read = adc_read, .write = adc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 2, .valid.max_access_size = 2,
};

/* ------------------------------------------------------------------ */
/* RTCT                                                                */
/* ------------------------------------------------------------------ */

static uint64_t rtct_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    int ch = (off - 0x30) / 0x20 + 0;
    TmuCh *c;

    if (off < 0x30 || ch > 5 || (off & 0x10) == 0x10 - 0x10 + 0x10 - 0x10 + 0 + 0) {
        /* fallthrough: handled below */
    }
    ch = ((off & 0xf0) - 0x30) / 0x20;
    if (off < 0x30 || ((off & 0xf0) < 0x30) || (((off & 0xf0) - 0x30) % 0x20)) {
        return 0;
    }
    c = &m->rtct[ch];
    tmu_sync(c);
    switch (off & 0xf) {
    case 0x0: return c->running ? 3 : 0;   /* bit1: start acknowledged */
    case 0x4: return c->tcor;
    case 0x8: return c->tcnt;
    case 0xc: return c->unie | (c->unf << 1);
    }
    return 0;
}

static void rtct_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    EXW_TRACE(LOG_UNIMP, "TRACE rtct w %x=%x pc=%x\n", (unsigned)off, (unsigned)v, m->env->pc);
    int ch;
    TmuCh *c;

    if (off < 0x30 || (((off & 0xf0) - 0x30) % 0x20)) {
        return;
    }
    ch = ((off & 0xf0) - 0x30) / 0x20;
    c = &m->rtct[ch];
    tmu_sync(c);
    switch (off & 0xf) {
    case 0x0:
        if ((v & 1) && !c->running) {
            c->running = true;
            c->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        } else if (!(v & 1)) {
            c->running = false;
        }
        break;
    case 0x4: c->tcor = v; break;
    case 0x8:
        c->tcnt = v;
        c->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        break;
    case 0xc:
        if (!(v & 2)) {
            c->unf = false;
            intr_ack(m, c->intr);
        }
        c->unie = v & 1;
        if (c->unie && c->unf) {
            intr_raise(m, c->intr);
        } else {
            intr_ack(m, c->intr);
        }
        break;
    }
    tmu_resched(c);
}

static const MemoryRegionOps rtct_ops = {
    .read = rtct_read, .write = rtct_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* DMAC (synchronous transfers)                                        */
/* ------------------------------------------------------------------ */

#define DMA_DE 1u
#define DMA_TE 2u
#define DMA_IE 4u
#define DMA_HE (1u << 19)
#define DMA_HIE (1u << 18)
#define DMA_RPT(c) (((c) >> 25) & 7)
#define DMA_RS(c) (((c) >> 8) & 15)
static void scif_dma_kick(ExwordMachine *m);

static bool dma_scif_channel(ExwordMachine *m, int ch)
{
    uint32_t c=m->dchcr[ch];
    return DMA_RS(c)==8 && ((m->dmars[ch/2] >> (8*(ch&1))) & 255)==0x21 &&
           (m->ddar[ch] & 0x1fffffff)==0x0441000c;
}

static void dma_irq(ExwordMachine *m, int ch)
{
    static const int irqs[]={INTR_DMA0,INTR_DMA1,INTR_DMA2,INTR_DMA3,INTR_DMA4,INTR_DMA5};
    uint32_t c=m->dchcr[ch];
    if ((c & DMA_DE) && (((c & DMA_TE) && (c & DMA_IE)) ||
                         ((c & DMA_HE) && (c & DMA_HIE)))) {
        intr_raise(m,irqs[ch]);
    } else {
        intr_ack(m,irqs[ch]);
    }
}

static void dma_run(ExwordMachine *m, int ch)
{
    AddressSpace *as = &address_space_memory;
    uint32_t chcr = m->dchcr[ch];
    int ts = ((chcr >> 20) & 3) << 2 | ((chcr >> 3) & 3);
    int sm = (chcr >> 12) & 3, dm = (chcr >> 14) & 3;
    int loops, sz;
    bool quad = false;

    if (nand_dma(m, ch)) {
        return;
    }
    /* SCIF transfers are triggered by FIFO space, never by writing DE. */
    if (dma_scif_channel(m,ch)) {
        scif_dma_kick(m);
        return;
    }
    if (DMA_RS(chcr)==8) {
        return; /* other peripheral requests not modeled here */
    }
    if (!(chcr & 1) || (chcr & 2) || !(m->dmaor & 1) || (m->dmaor & 6)) {
        return;
    }
    switch (ts) {
    case 0: loops = 1; sz = 1; break;
    case 1: loops = 1; sz = 2; break;
    case 2: loops = 1; sz = 4; break;
    case 3: case 11: loops = 2; sz = 8; quad = true; break;
    case 4: case 12: loops = 4; sz = 8; quad = true; break;
    case 7: loops = 1; sz = 8; quad = true; break;
    default:
        qemu_log_mask(LOG_UNIMP, "exword: dma ch%d bad size ts=%d\n", ch, ts);
        return;
    }
    while (m->dtcr[ch]) {
        for (int i = 0; i < loops; i++) {
            hwaddr sa = m->dsar[ch] + (sm == 3 ? i * sz : 0);
            hwaddr da = m->ddar[ch] + (dm == 3 ? i * sz : 0);
            uint64_t v;

            switch (sz) {
            case 1: v = address_space_ldub(as, sa, MEMTXATTRS_UNSPECIFIED, NULL);
                    address_space_stb(as, da, v, MEMTXATTRS_UNSPECIFIED, NULL); break;
            case 2: v = address_space_lduw_be(as, sa, MEMTXATTRS_UNSPECIFIED, NULL);
                    address_space_stw_be(as, da, v, MEMTXATTRS_UNSPECIFIED, NULL); break;
            case 4: v = address_space_ldl_be(as, sa, MEMTXATTRS_UNSPECIFIED, NULL);
                    address_space_stl_be(as, da, v, MEMTXATTRS_UNSPECIFIED, NULL); break;
            default: v = address_space_ldq_be(as, sa, MEMTXATTRS_UNSPECIFIED, NULL);
                     address_space_stq_be(as, da, v, MEMTXATTRS_UNSPECIFIED, NULL); break;
            }
            if (sm == 1) { m->dsar[ch] += sz; } else if (sm == 2) { m->dsar[ch] -= sz; }
            if (dm == 1) { m->ddar[ch] += sz; } else if (dm == 2) { m->ddar[ch] -= sz; }
        }
        m->dtcr[ch]--;
    }
    (void)quad;
    m->dchcr[ch] |= 2;
}

static int dma_chan(hwaddr phys)
{
    switch (phys & 0xf0) {
    case 0x20: return 0;
    case 0x30: return 1;
    case 0x40: return 2;
    case 0x50: return 3;
    case 0x70: return 4;
    case 0x80: return 5;
    }
    return -1;
}

static uint64_t dma_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    hwaddr phys = 0xfe008020 + off;
    int ch;

    if (phys == 0xfe008060) {
        return m->dmaor;
    }
    if (phys >= 0xfe008120 && phys < 0xfe008160 && size == 4) {
        ch=(phys-0xfe008120)/16;
        switch (phys&15) {
        case 0: return m->dsarb[ch];
        case 4: return m->ddarb[ch];
        case 8: return m->dtcrb[ch];
        }
        return 0;
    }
    ch = dma_chan(phys);
    if (ch >= 0 && size == 4) {
        switch (phys & 0xf) {
        case 0: return m->dsar[ch];
        case 4: return m->ddar[ch];
        case 8: return m->dtcr[ch];
        case 12: return m->dchcr[ch];
        }
    }
    return 0;
}

static void dma_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    hwaddr phys = 0xfe008020 + off;
    int ch;

    if (phys == 0xfe008060) {
        m->dmaor = v;
        for (ch = 0; ch < 6; ch++) {
            dma_run(m, ch);
        }
        return;
    }
    if (phys >= 0xfe008120 && phys < 0xfe008160 && size == 4) {
        ch=(phys-0xfe008120)/16;
        switch (phys&15) {
        case 0: m->dsarb[ch]=v; break;
        case 4: m->ddarb[ch]=v; break;
        case 8: m->dtcrb[ch]=v & 0xffffff; break;
        }
        return;
    }
    ch = dma_chan(phys);
    if (ch >= 0 && size == 4) {
        switch (phys & 0xf) {
        case 0: m->dsar[ch] = v; break;
        case 4: m->ddar[ch] = v; break;
        case 8: m->dtcr[ch] = v; break;
        case 12: {
            uint32_t old=m->dchcr[ch];
            /* HE and TE are set by hardware and cleared by a zero write. */
            m->dchcr[ch]=(v & ~(DMA_HE|DMA_TE)) | (old & v & (DMA_HE|DMA_TE));
            dma_irq(m,ch);
            dma_run(m, ch);
            break;
        }
        }
    }
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read, .write = dma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

static uint64_t dmars_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m=opaque;
    return off%4==0 && size==2 ? m->dmars[off/4] : 0;
}
static void dmars_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m=opaque;
    if (off%4==0 && size==2) {
        m->dmars[off/4]=v;
        scif_dma_kick(m);
    }
}
static const MemoryRegionOps dmars_ops={
    .read=dmars_read,.write=dmars_write,.endianness=DEVICE_BIG_ENDIAN,
    .valid.min_access_size=2,.valid.max_access_size=2,
};

/* ------------------------------------------------------------------ */
/* KEYSC                                                               */
/* ------------------------------------------------------------------ */

static void key_update_irq(ExwordMachine *m)
{
    if (m->key_flags & (m->key_enable >> 8) & 0x7f) {
        intr_raise(m, INTR_KIU);
    } else {
        intr_ack(m, INTR_KIU);
    }
}

static void key_cb(void *opaque)
{
    ExwordMachine *m = opaque;
    bool held = false;
    int i, bits = 0;

    for (i = 0; i < 6; i++) {
        held |= m->keys[i] != 0;
        bits += ctpop16(m->keys[i]);
    }
    if (held || memcmp(m->keys, m->key_last, sizeof(m->keys))) {
        memcpy(m->key_last, m->keys, sizeof(m->keys));
        m->key_flags |= held ? 2 : 2 | 4; /* 4: all keys released */
        if (bits == 1) {
            m->key_flags |= 8;
        }
        key_update_irq(m);
        /*
         * In software/R-standby (STBCR bit 7 / bit 5) the KEYSC wakes the
         * CPU even though the firmware has zeroed every INTC priority.
         */
        if (m->cs->halted && (m->key_flags & (m->key_enable >> 8) & 0x7f) &&
            (((uint8_t *)memory_region_get_ram_ptr(&m->lat[7]))[0x23] & 0xa0)) {
            m->cs->halted = 0;
            qemu_cpu_kick(m->cs);
        }
    }
    timer_mod(m->key_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000000);
}

static uint64_t key_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint64_t v = 0;

    if (off < 0xc && size == 2) {
        return m->keys[off / 2];
    }
    if (off == 0x12 && size == 2) { /* KIUSTATEREG: 1 = idle */
        for (int i = 0; i < 6; i++) {
            if (m->keys[i]) {
                return 0;
            }
        }
        return 1;
    }
    if (off == 0x14 && size == 2) {
        return m->key_enable | m->key_flags | 2;
    }
    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | m->key_latch[off + i];
    }
    return v;
}

static void key_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    if (off == 0x14 && size == 2) {
        m->key_flags &= ~v & 0x7f;
        m->key_enable = v & 0xef00;
        key_update_irq(m);
        return;
    }
    for (unsigned i = 0; i < size; i++) {
        m->key_latch[off + i] = v >> (8 * (size - 1 - i));
    }
}

static const MemoryRegionOps key_ops = {
    .read = key_read, .write = key_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* RTC                                                                 */
/* ------------------------------------------------------------------ */

static uint8_t bcd(int v)
{
    return ((v / 10) << 4) | (v % 10);
}

static int rtc_unbcd(unsigned v)
{
    int n = 0, scale = 1;

    do {
        if ((v & 15) > 9) {
            return -1;
        }
        n += (v & 15) * scale;
        scale *= 10;
        v >>= 4;
    } while (v);
    return n;
}

static int64_t rtc_virtual_us(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000;
}

static int64_t rtc_now(ExwordMachine *m)
{
    return m->rtc_base_us + rtc_virtual_us();
}

static void rtc_snapshot(ExwordMachine *m, uint16_t *reg)
{
    int64_t us = rtc_now(m);
    GDateTime *t = g_date_time_new_from_unix_utc(us / 1000000);
    int y = g_date_time_get_year(t);

    reg[0] = (us % 1000000) * 128 / 1000000;
    reg[1] = bcd(g_date_time_get_second(t));
    reg[2] = bcd(g_date_time_get_minute(t));
    reg[3] = bcd(g_date_time_get_hour(t));
    reg[4] = (g_date_time_get_day_of_week(t) + m->rtc_wday_offset + 7) % 7;
    reg[5] = bcd(g_date_time_get_day_of_month(t));
    reg[6] = bcd(g_date_time_get_month(t));
    reg[7] = (bcd(y / 100) << 8) | bcd(y % 100);
    g_date_time_unref(t);
}

/* CY443 stops and resets the divider, writes the calendar in BCD
 * (year first, seconds last), then sets START. Commit as a single date
 * so intermediate combinations such as Feb 31 cannot lose writes. */
static void rtc_resume(ExwordMachine *m)
{
    uint16_t *r = m->rtc_stopped;
    int y = rtc_unbcd(r[7]), mon = rtc_unbcd(r[6]);
    int d = rtc_unbcd(r[5]), h = rtc_unbcd(r[3]);
    int min = rtc_unbcd(r[2]), sec = rtc_unbcd(r[1]);
    GDateTime *t = NULL;

    if (y >= 1 && y <= 9999 && mon >= 1 && mon <= 12 &&
        d >= 1 && d <= 31 && h >= 0 && h < 24 &&
        min >= 0 && min < 60 && sec >= 0 && sec < 60) {
        t = g_date_time_new_utc(y, mon, d, h, min, sec);
    }
    if (!t) {
        qemu_log_mask(LOG_GUEST_ERROR, "exword: invalid RTC calendar on START\n");
        return;
    }
    m->rtc_base_us = g_date_time_to_unix(t) * 1000000LL +
                     (int64_t)r[0] * 1000000 / 128 - rtc_virtual_us();
    m->rtc_wday_offset = (r[4] % 7 + 7 - g_date_time_get_day_of_week(t)) % 7;
    g_date_time_unref(t);
}

static void rtc_arm(ExwordMachine *m)
{
    static const int div[8] = { 0, 128, 512, 2048, 8192, 16384, 32768, 65536 };
    int pes = (m->rcr2 >> 4) & 7;

    if (div[pes]) {
        int64_t period = (int64_t)div[pes] * 1000000000LL / 32768;
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_mod(m->rtc_timer, (now / period + 1) * period);
    } else {
        timer_del(m->rtc_timer);
    }
}

static void rtc_carry_arm(ExwordMachine *m)
{
    timer_del(m->rtc_carry_timer);
    if (m->rcr2 & 1) {
        timer_mod(m->rtc_carry_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (1000000 - rtc_now(m) % 1000000) * 1000);
    }
}

static void rtc_rcr1_irq(ExwordMachine *m)
{
    if ((m->rcr1 & 0x90) == 0x90) {
        intr_raise(m, INTR_CUI);
    } else {
        intr_ack(m, INTR_CUI);
    }
    if ((m->rcr1 & 9) == 9) {
        intr_raise(m, INTR_ALI);
    } else {
        intr_ack(m, INTR_ALI);
    }
}

static void rtc_carry_cb(void *opaque)
{
    ExwordMachine *m = opaque;

    if (m->rcr2 & 1) {
        m->rcr1 |= 0x80;
        rtc_rcr1_irq(m);
        rtc_carry_arm(m);
    }
}

static void rtc_cb(void *opaque)
{
    ExwordMachine *m = opaque;

    m->rcr2 |= 0x80;
    intr_raise(m, INTR_PRI);
    rtc_arm(m);
}

static uint64_t rtc_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint16_t reg[8];

    if (off <= 0x0e && !(off & 1)) {
        if (m->rcr2 & 1) {
            rtc_snapshot(m, reg);
            return reg[off / 2];
        }
        return m->rtc_stopped[off / 2];
    }
    switch (off) {
    case 0x10: return m->rsecar;
    case 0x12: return m->rminar;
    case 0x14: return m->rhar;
    case 0x16: return m->rwkar;
    case 0x18: return m->rdayar;
    case 0x1a: return m->rmonar;
    case 0x1c: return m->rcr1;
    case 0x1e: return m->rcr2;
    case 0x20: return m->ryrar;
    case 0x24: return m->rcr3;
    default: return 0;
    }
}

static void rtc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    if (off >= 2 && off <= 0x0e && !(off & 1)) {
        if (!(m->rcr2 & 1)) {
            m->rtc_stopped[off / 2] = v & (off == 0x0e ? 0xffff : 0xff);
        }
        return;
    }
    switch (off) {
    case 0x10: m->rsecar = v; break;
    case 0x12: m->rminar = v; break;
    case 0x14: m->rhar = v; break;
    case 0x16: m->rwkar = v; break;
    case 0x18: m->rdayar = v; break;
    case 0x1a: m->rmonar = v; break;
    case 0x1c:
        /* CF/AF are write-zero-to-clear; firmware writes 1 to preserve AF. */
        m->rcr1 = (v & 0x18) | (m->rcr1 & v & 0x81);
        rtc_rcr1_irq(m);
        break;
    case 0x1e: {
        uint8_t old = m->rcr2;

        EXW_TRACE(LOG_UNIMP, "TRACE rtc rcr2=%x pc=%x\n", (unsigned)v, m->env->pc);
        if ((old & 1) && !(v & 1)) {
            rtc_snapshot(m, m->rtc_stopped);
        }
        if (v & 2) {
            if ((old & 1) && (v & 1)) {
                rtc_snapshot(m, m->rtc_stopped);
            }
            m->rtc_stopped[0] = 0;
            m->rcr1 &= ~0x80;
            rtc_rcr1_irq(m);
        }
        if ((v & 1) && (!(old & 1) || (v & 2))) {
            rtc_resume(m);
        }
        /* RESET and ADJ are self-clearing. Preserve the observed software
         * ability to assert PEF for the standby wake path. */
        m->rcr2 = v & ~6u;
        if (v & 0x80) {
            intr_raise(m, INTR_PRI);
        } else {
            intr_ack(m, INTR_PRI);
        }
        if ((old ^ v) & 0x70 || !timer_pending(m->rtc_timer)) {
            rtc_arm(m);
        }
        if (((old ^ v) & 1) || (v & 2)) {
            rtc_carry_arm(m);
        }
        break;
    }
    case 0x20: m->ryrar = v; break;
    case 0x24: m->rcr3 = v; break;
    }
}

static const MemoryRegionOps rtc_ops = {
    .read = rtc_read, .write = rtc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 2,
};

/* ------------------------------------------------------------------ */
/* CCN and misc                                                        */
/* ------------------------------------------------------------------ */

static uint64_t ccn_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    CPUSH4State *env = m->env;

    if (size == 4) {
        switch (off) {
        case 0x00: return env->pteh;
        case 0x04: return env->ptel;
        case 0x08: return env->ttb;
        case 0x0c: return env->tea;
        case 0x10: return env->mmucr;
        case 0x1c: return m->ccr;
        case 0x20: return env->tra;
        case 0x24: return env->expevt;
        case 0x28: return env->intevt;
        }
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | m->ccn[off + i];
    }
    return v;
}

static void ccn_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    CPUSH4State *env = m->env;

    if (size == 4) {
        switch (off) {
        case 0x00:
            if ((env->pteh & 0xff) != (v & 0xff)) {
                tlb_flush(m->cs);
            }
            env->pteh = v;
            return;
        case 0x04: env->ptel = v; return;
        case 0x08: env->ttb = v; return;
        case 0x0c: env->tea = v; return;
        case 0x10:
            if (v & MMUCR_TI) {
                cpu_sh4_invalidate_tlb(env);
            }
            env->mmucr = v & ~MMUCR_TI;
            return;
        case 0x1c: m->ccr = v; return;
        case 0x20: env->tra = v & 0x7ff; return;
        case 0x24: env->expevt = v & 0x7ff; return;
        case 0x28: env->intevt = v & 0x7ff; return;
        }
    }
    for (unsigned i = 0; i < size; i++) {
        m->ccn[off + i] = v >> (8 * (size - 1 - i));
    }
}

/* SH7305 CPU operation mode. Bit 3 (INTMU) is consumed by the CPU
 * interrupt entry path. Other bits are retained for driver save/restore. */
static uint64_t cpuopm_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    return m->env->cpuopm;
}

static void cpuopm_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    ExwordMachine *m = opaque;
    m->env->cpuopm = value;
}

static const MemoryRegionOps cpuopm_ops = {
    .read = cpuopm_read, .write = cpuopm_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static const MemoryRegionOps ccn_ops = {
    .read = ccn_read, .write = ccn_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};


/* ------------------------------------------------------------------ */
/* UBC (User Break Controller) at 0xff200000                           */
/* ------------------------------------------------------------------ */

#define UBC_CCMFR 0x600
#define UBC_CBCR  0x620

static bool ubc_chan_on(const struct SH4UBC *u, int ch)
{
    return (u->cbr[ch] & 1) && (u->crr[ch] & 1) && ((u->cbr[ch] >> 4) & 1);
}

static void ubc_sync(ExwordMachine *m)
{
    struct SH4UBC *u = &m->env->ubc;
    bool act = ubc_chan_on(u, 0) || ubc_chan_on(u, 1);

    if (!act) {
        u->post = 0;
    }
    if (act != u->active) {
        u->active = act;
        /* TBs are keyed on TB_FLAG_UBC but chained ones must be dropped */
        tb_flush(m->cs);
    }
}

static uint64_t ubc_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    struct SH4UBC *u = &m->env->ubc;

    switch (off) {
    case 0x00: return u->cbr[0];
    case 0x04: return u->crr[0];
    case 0x08: return u->car[0];
    case 0x0c: return u->camr[0];
    case 0x20: return u->cbr[1];
    case 0x24: return u->crr[1];
    case 0x28: return u->car[1];
    case 0x2c: return u->camr[1];
    case 0x30: return u->cdr1;
    case 0x34: return u->cdmr1;
    case 0x38: return u->cetr1;
    case UBC_CCMFR: return u->ccmfr;
    case UBC_CBCR: return u->cbcr;
    }
    return 0;
}

static void ubc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    struct SH4UBC *u = &m->env->ubc;

    switch (off) {
    case 0x00: u->cbr[0] = v; break;
    case 0x04: u->crr[0] = v; break;
    case 0x08: u->car[0] = v; break;
    case 0x0c: u->camr[0] = v; break;
    case 0x20: u->cbr[1] = v; break;
    case 0x24: u->crr[1] = v; break;
    case 0x28: u->car[1] = v; break;
    case 0x2c: u->camr[1] = v; break;
    case 0x30: u->cdr1 = v; break;
    case 0x34: u->cdmr1 = v; break;
    case 0x38: u->cetr1 = v; break;
    case UBC_CCMFR: u->ccmfr &= v | ~3u; break;     /* write 0 to clear */
    case UBC_CBCR: u->cbcr = v & 1; break;
    default: return;
    }
    ubc_sync(m);
}

static const MemoryRegionOps ubc_ops = {
    .read = ubc_read, .write = ubc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* BTU register block at 0xff280000 (SH7305, as driven by cpjvm-rs and */
/* the exword btu.c driver); the unit itself is target/sh4/btu.c       */
/* ------------------------------------------------------------------ */

#define BTU_SIGNATURE 0x000edcba

static uint64_t btu_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;

    return off < 0x50 ? m->env->btu.ctl[off / 4] : 0;
}

static void btu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    uint32_t *ctl = m->env->btu.ctl;

    if (off >= 0x50) {
        return;
    }
    ctl[off / 4] = v;
    if (off == 0x18) {
        ctl[7] = v;                              /* writing +18 reloads +1C */
    }
}

static const MemoryRegionOps btu_ops = {
    .read = btu_read, .write = btu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* SCIF0 at 0x04410000 (register semantics follow clemu's scif.rs)     */
/* ------------------------------------------------------------------ */

#define FS_ER   0x0080
#define FS_TEND 0x0040
#define FS_TDFE 0x0020
#define FS_BRK  0x0010
#define FS_RDF  0x0002
#define FS_DR   0x0001
#define SCR_TIE 0x0080
#define SCR_RIE 0x0040
#define SCR_TEIE 0x0008

static void scif_refresh(ExwordMachine *m)
{
    static const int rtrg[4] = { 1, 4, 8, 14 };
    int trig = rtrg[(m->scfcr >> 6) & 3];
    bool irq;

    m->scfsr &= ~(FS_DR | FS_RDF);
    if (m->scif_nrx >= trig) {
        m->scfsr |= FS_RDF;
    } else if (m->scif_nrx > 0) {
        m->scfsr |= FS_DR;
    }
    static const unsigned ttrg[]={8,4,2,1};
    m->scfsr &= ~(FS_TEND|FS_TDFE);
    if (!m->scif_ntx) m->scfsr |= FS_TEND;
    if (m->scif_ntx <= ttrg[(m->scfcr>>4)&3] && !m->scif_tdfe_ack)
        m->scfsr |= FS_TDFE;
    bool dma_tx=false;
    for (int ch=0;ch<6;ch++) {
        if (dma_scif_channel(m,ch) && (m->dchcr[ch]&DMA_DE)) dma_tx=true;
    }

    irq = ((m->scscr & 0x10) && (m->scscr & SCR_RIE) &&
           (m->scfsr & 0x93)) ||
          (!dma_tx && (m->scscr & 0x20) && (m->scscr & SCR_TIE) &&
           (m->scfsr & FS_TDFE)) ||
          ((m->scscr & 0x10) && (m->scscr & SCR_TEIE) && (m->scfsr & 0x90));
    if (irq != m->scif_irq) {
        m->scif_irq = irq;
        if (irq) {
            intr_raise(m, INTR_SCIF);
        } else {
            intr_ack(m, INTR_SCIF);
        }
    }
}

/* The synchronous clock is derived from the guest's CPG and BRR settings.
 * Batches of <=8 bytes are scheduled on virtual time, not host wall time.
 * Only DMA-originated bytes use the optional second serial backend; this
 * keeps the ROM-free firmware's diagnostic CPU writes out of audio captures.
 */
static uint64_t scif_byte_ns(ExwordMachine *m)
{
    AddressSpace *as=&address_space_memory;
    uint32_t frq=address_space_ldl_be(as,0x04150000,MEMTXATTRS_UNSPECIFIED,NULL);
    uint32_t pll=address_space_ldl_be(as,0x04150024,MEMTXATTRS_UNSPECIFIED,NULL);
    uint32_t fll=address_space_ldl_be(as,0x04150050,MEMTXATTRS_UNSPECIFIED,NULL);
    uint64_t hz=32768;
    if (pll & 0x1000) hz*=MAX(1u,(fll&2047u)>>(((fll>>14)&3)==1));
    if (pll & 0x4000) hz*=((frq>>24)&63)+1;
    hz >>= (frq&15)+1;
    /* Synthetic boot without initialized CPG has the normal 29.4912 MHz
     * peripheral clock. Synchronous mode uses /4; asynchronous uses /32.
     * Byte framing is timed but not serialized on physical pins. */
    if (!frq && !pll && !fll) hz=29491200;
    bool sync=m->scsmr&0x80;
    uint64_t denom=(sync?4u:32u)*(m->scbrr+1u)*(1u<<(2*(m->scsmr&3)));
    unsigned bits=sync?8:(1+((m->scsmr&0x40)?7:8)+
                         !!(m->scsmr&0x20)+((m->scsmr&8)?2:1));
    return MAX(UINT64_C(1), (NANOSECONDS_PER_SECOND*denom*bits + MAX(hz,1)/2)/MAX(hz,1));
}

static bool scif_dma_ready(ExwordMachine *m,int ch)
{
    uint32_t c=m->dchcr[ch];
    return dma_scif_channel(m,ch) && (c&DMA_DE) &&
           !(c&DMA_TE) && !(m->dmaor&6) && (m->dmaor&1) &&
           (m->scscr&0xa0)==0xa0 && !(m->scfcr&4) &&
           !(c&((3u<<20)|(3u<<3))) && m->dtcr[ch];
}

static void scif_dma_kick(ExwordMachine *m)
{
    if (!m->scif_tx_timer) return;
    if ((m->scscr&0xa0)==0xa0 && !(m->scfcr&4)) {
        static const unsigned ttrg[]={8,4,2,1};
        if (m->scif_ntx<=ttrg[(m->scfcr>>4)&3]) {
            for (int ch=0;ch<6;ch++) {
                while (m->scif_ntx<16 && scif_dma_ready(m,ch)) {
                    uint32_t c=m->dchcr[ch], rpt=DMA_RPT(c);
                    uint8_t b=address_space_ldub(&address_space_memory,
                        m->dsar[ch],MEMTXATTRS_UNSPECIFIED,NULL);
                    m->scif_tx_dma[m->scif_ntx]=true;
                    m->scif_tx[m->scif_ntx++]=b;
                    int sm=(c>>12)&3;
                    if (sm==1) m->dsar[ch]++;
                    else if (sm==2) m->dsar[ch]--;
                    m->dtcr[ch]--;
                    if (ch<4 && rpt>=1 && rpt<=3 && m->dtcr[ch] &&
                        (c&DMA_HIE) && m->dtcr[ch]==m->dtcrb[ch]/2) {
                        m->dchcr[ch]|=DMA_HE;
                        qemu_log_mask(CPU_LOG_INT, "SCIF DMA%d HE TCR=%u sent=%" PRIu64 " ns=%" PRId64 "\n",
                            ch,m->dtcr[ch],m->scif_dma_tx_bytes,
                            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
                        dma_irq(m,ch);
                    }
                    if (!m->dtcr[ch]) {
                        m->dchcr[ch]|=DMA_TE;
                        qemu_log_mask(CPU_LOG_INT, "SCIF DMA%d TE TCR=0 sent=%" PRIu64 " ns=%" PRId64 "\n",
                            ch,m->scif_dma_tx_bytes,
                            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
                        if (ch<4 && rpt>=1 && rpt<=3 && m->dtcrb[ch]) {
                            if (rpt==1 || rpt==3) m->dsar[ch]=m->dsarb[ch];
                            if (rpt==1 || rpt==2) m->ddar[ch]=m->ddarb[ch];
                            m->dtcr[ch]=m->dtcrb[ch];
                        }
                        dma_irq(m,ch);
                    }
                }
            }
        }
    }
    if ((m->scscr&0x20) && !(m->scfcr&4)) {
        if (m->scif_ntx && !timer_pending(m->scif_tx_timer)) {
            /* Advance the original deadline rather than accumulating host
             * timer-dispatch latency on every FIFO batch. Reset the phase
             * only when there was a genuine empty-FIFO gap. */
            if (!m->scif_tx_deadline)
                m->scif_tx_deadline=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            m->scif_tx_deadline+=MIN(m->scif_ntx,8u)*scif_byte_ns(m);
            timer_mod(m->scif_tx_timer,m->scif_tx_deadline);
        }
    }
    scif_refresh(m);
}

static void scif_tx_cb(void *opaque)
{
    ExwordMachine *m=opaque;
    if (!(m->scscr&0x20) || (m->scfcr&4)) {
        m->scif_tx_deadline=0;
        return;
    }
    unsigned n=MIN(m->scif_ntx,8u);
    /* Preserve byte order, including mixed CPU/DMA producers. CPU writes
     * use serial0; DMA writes use serial1 if present. In loopback, receive
     * the same transmitted bytes instead of writing to the host. */
    unsigned pos=0;
    while (pos<n) {
        bool dma=m->scif_tx_dma[pos];
        unsigned end=pos+1;
        while (end<n && m->scif_tx_dma[end]==dma) end++;
        CharBackend *out=dma && m->scif_dma_capture?
            &m->scif_dma_chr:&m->scif_chr;
        if (m->scfcr&1) {
            if ((m->scscr&0x10) && !(m->scfcr&2)) {
                for (unsigned i=pos;i<end;i++) {
                    if (m->scif_nrx<16) m->scif_rx[m->scif_nrx++]=m->scif_tx[i];
                    else m->sclsr|=1;
                }
            }
        } else if (qemu_chr_fe_backend_connected(out)) {
            qemu_chr_fe_write_all(out,m->scif_tx+pos,end-pos);
        }
        if (dma) m->scif_dma_tx_bytes+=end-pos;
        pos=end;
    }
    m->scif_ntx-=n;
    /* A new transmit event can reassert the acknowledged FIFO-empty flag.
     * Do not keep delivering an IRQ in the gap between FIFO drain events. */
    if (n) m->scif_tdfe_ack=false;
    memmove(m->scif_tx,m->scif_tx+n,m->scif_ntx);
    memmove(m->scif_tx_dma,m->scif_tx_dma+n,
            m->scif_ntx*sizeof(m->scif_tx_dma[0]));
    scif_dma_kick(m);
    if (!m->scif_ntx) m->scif_tx_deadline=0;
}

static int scif_can_read(void *opaque)
{
    ExwordMachine *m = opaque;

    if (!(m->scscr&0x10) || (m->scfcr&3)) return 0;
    return 16 - m->scif_nrx;
}

static void scif_rx(void *opaque, const uint8_t *buf, int size)
{
    ExwordMachine *m = opaque;

    for (int i = 0; i < size && m->scif_nrx < 16; i++) {
        m->scif_rx[m->scif_nrx++] = buf[i];
    }
    scif_refresh(m);
}

static uint64_t scif_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    uint64_t v = 0;

    switch (off) {
    case 0x00: return m->scsmr;
    case 0x04: return m->scbrr;
    case 0x08: return m->scscr;
    case 0x10: scif_refresh(m); return m->scfsr;
    case 0x14:
        if (m->scif_nrx) {
            v = m->scif_rx[0];
            memmove(m->scif_rx, m->scif_rx + 1, --m->scif_nrx);
            scif_refresh(m);
            qemu_chr_fe_accept_input(&m->scif_chr);
        }
        return v;
    case 0x18: return m->scfcr;
    case 0x1c: return (m->scif_ntx<<8)|m->scif_nrx;
    case 0x24: return m->sclsr;
    }
    return 0;
}

static void scif_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    switch (off) {
    case 0x00: m->scsmr = v & 0xfb; break;
    case 0x04: m->scbrr = v; break;
    case 0x08: m->scscr = v & 0xfffb; break;
    case 0x0c: {
        uint8_t c = v;
        if (m->scscr&0x20) {
            if (!(m->scfcr&4) && m->scif_ntx<16) {
                m->scif_tx_dma[m->scif_ntx]=false;
                m->scif_tx[m->scif_ntx++]=c;
            }
        } else if (!m->scif_strict &&
                   qemu_chr_fe_backend_connected(&m->scif_chr)) {
            /* Legacy native-test firmware writes diagnostics with TE off. */
            qemu_chr_fe_write_all(&m->scif_chr,&c,1);
        }
        break;
    }
    case 0x10:                                  /* write 0 to clear */
        if (!(v & FS_TDFE) && m->scif_ntx) m->scif_tdfe_ack=true;
        m->scfsr &= v | 0xff0c;
        break;
    case 0x18:
        m->scfcr = v & 0x7ff;
        if (v & 4) { m->scif_ntx=0; m->scif_tdfe_ack=false; m->scif_tx_deadline=0; timer_del(m->scif_tx_timer); }
        if (v & 2) {                            /* RFRST */
            m->scif_nrx = 0;
        }
        break;
    case 0x24: m->sclsr &= v; break;
    default: return;
    }
    if (!(m->scscr&0x20)) {
        timer_del(m->scif_tx_timer);
        m->scif_tx_deadline=0;
    }
    scif_dma_kick(m);
    if ((off==0x08 || off==0x18) && scif_can_read(m)>0)
        qemu_chr_fe_accept_input(&m->scif_chr);
}

static const MemoryRegionOps scif_ops = {
    .read = scif_read, .write = scif_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};


/* ------------------------------------------------------------------ */
/* USB function controller (SH7305 USBHS) at 0x04d80000                */
/*                                                                     */
/* The bus side is a chardev ("usbbridge=<id>" machine option) speaking a    */
/* tiny URB-level protocol, frames are  type:u8 len:u16be payload :    */
/*   host->dev 01 RESET | 02 SETUP[8] | 03 OUT[ep,data..] | 04 INREQ[ep,u16 max] */
/*   dev->host 81 IN[ep,data..] | 82 STALL[ep] | 83 ACK[ep] | 84 EVENT[kind] */
/* tools/usbhost.py implements the host side.                          */
/* ------------------------------------------------------------------ */

#define USB_NPIPE   10
#define USB_PKT     512
#define USB_RXQ     8

#define UI_VBINT 0x8000
#define UI_DVST  0x1000
#define UI_CTRT  0x0800
#define UI_BEMP  0x0400
#define UI_NRDY  0x0200
#define UI_BRDY  0x0100
#define UI_VBSTS 0x0080
#define UI_VALID 0x0008

typedef struct UsbPipe {
    uint16_t cfg, maxp, ctr, buf, peri;
    uint8_t rxq[USB_RXQ][USB_PKT];
    int rxl[USB_RXQ], rxhead, rxcnt, rxpos;
    uint8_t tx[USB_PKT]; int txlen;
    uint8_t txq[USB_RXQ][USB_PKT]; int txql[USB_RXQ], txhead, txcnt;
    int in_req;
} UsbPipe;

typedef struct UsbDev {
    uint16_t syscfg, buswait, sysstat, dvstctr, intenb0, intenb1;
    uint16_t brdyenb, nrdyenb, bempenb, brdysts, nrdysts, bempsts;
    uint16_t intsts0;               /* latched: VBINT DVST CTRT VALID */
    uint16_t sofcfg, usbaddr, usbreq, usbval, usbindx, usbleng, pipesel;
    uint16_t fifosel[3], dcpcfg, dcpmaxp, reg_c2, testmode;
    int dvsq, ctsq;
    bool vbus, ccpl_done, ack_pending, ack_stall;
    UsbPipe pipe[USB_NPIPE];
    uint8_t latch[0x100];
    uint8_t fr[8]; int frlen, frneed;   /* frame reassembly */
} UsbDev;

static bool exword_vbus(ExwordMachine *m)
{
    return m->usb && m->usb->vbus;
}

static void usb_tx(ExwordMachine *m, uint8_t type, uint8_t ep,
                   const uint8_t *d, int n)
{
    uint8_t h[4] = { type, (n + 1) >> 8, (n + 1) & 0xff, ep };

    if (qemu_chr_fe_backend_connected(&m->usb_chr)) {
        qemu_chr_fe_write_all(&m->usb_chr, h, 4);
        if (n) {
            qemu_chr_fe_write_all(&m->usb_chr, d, n);
        }
    }
}

static void usb_update_irq(ExwordMachine *m)
{
    UsbDev *u = m->usb;
    uint16_t st = u->intsts0 & (UI_VBINT | UI_DVST | UI_CTRT);
    bool irq;

    if (u->bempsts & u->bempenb) { st |= UI_BEMP; }
    if (u->nrdysts & u->nrdyenb) { st |= UI_NRDY; }
    if (u->brdysts & u->brdyenb) { st |= UI_BRDY; }
    /* BRDY (bit 8) signals received data to the interrupt-driven driver. */
    irq = (st & u->intenb0 & 0xff00) != 0;
    if (irq) {
        intr_raise(m, INTR_USB0);
    } else {
        intr_ack(m, INTR_USB0);
    }
}

static UsbPipe *usb_find_pipe(UsbDev *u, int ep, bool in)
{
    if (ep == 0) {
        return &u->pipe[0];
    }
    for (int i = 1; i < USB_NPIPE; i++) {
        uint16_t c = u->pipe[i].cfg;
        if ((c & 0xf) == ep && !!(c & 0x10) == in && (c & 0xc000)) {
            return &u->pipe[i];
        }
    }
    return NULL;
}

static int usb_pipe_idx(UsbDev *u, UsbPipe *p) { return p - u->pipe; }

static void usb_try_send(ExwordMachine *m, UsbPipe *p)
{
    UsbDev *u = m->usb;
    int idx = usb_pipe_idx(u, p);

    while (p->txcnt > 0 && p->in_req > 0 && (p->ctr & 3) == 1) {
        usb_tx(m, 0x81, idx ? (p->cfg & 0xf) : 0, p->txq[p->txhead],
               p->txql[p->txhead]);
        p->txhead = (p->txhead + 1) % USB_RXQ;
        p->txcnt--;
        p->in_req--;
        if (p->txcnt == 0) {
            u->bempsts |= 1 << idx;
        }
    }
    if (idx == 0 && u->ack_pending && p->txcnt == 0) {
        u->ack_pending = false;
        usb_tx(m, u->ack_stall ? 0x82 : 0x83, 0, NULL, 0);
    }
    usb_update_irq(m);
}

static void usb_dvst(ExwordMachine *m, int dvsq)
{
    UsbDev *u = m->usb;

    u->dvsq = dvsq;
    u->intsts0 |= UI_DVST;
    usb_update_irq(m);
}

static void usb_setup(ExwordMachine *m, const uint8_t *s)
{
    UsbDev *u = m->usb;
    UsbPipe *p = &u->pipe[0];
    uint16_t val = s[2] | (s[3] << 8), leng = s[6] | (s[7] << 8);

    u->usbreq = (s[1] << 8) | s[0];
    u->usbval = val;
    u->usbindx = s[4] | (s[5] << 8);
    u->usbleng = leng;
    p->rxcnt = p->rxhead = p->rxpos = 0;
    p->txlen = 0; p->txcnt = p->txhead = 0; p->in_req = 0;
    u->ccpl_done = false; u->ack_pending = false;
    if (s[0] == 0x00 && s[1] == 0x05) {         /* SET_ADDRESS: in hardware */
        u->usbaddr = val & 0x7f;
        usb_dvst(m, val ? 2 : 1);
        usb_tx(m, 0x83, 0, NULL, 0);
        return;
    }
    p->ctr = (p->ctr & ~3) ;                    /* PID=NAK until firmware answers */
    u->ctsq = leng == 0 ? 5 : ((s[0] & 0x80) ? 1 : 3);
    u->intsts0 |= UI_VALID | UI_CTRT;
    usb_update_irq(m);
}

static void usb_host_pkt(ExwordMachine *m, int type, const uint8_t *d, int n)
{
    UsbDev *u = m->usb;

    switch (type) {
    case 0x01:                                  /* bus reset */
        u->usbaddr = 0;
        if (u->syscfg & 0x10) {                 /* DPRPU: we are attached */
            usb_dvst(m, 1);
        }
        break;
    case 0x02:
        if (n >= 8 && (u->syscfg & 0x10)) {
            usb_setup(m, d);
        }
        break;
    case 0x03:                                  /* OUT ep, data */
        if (n >= 1) {
            UsbPipe *p = usb_find_pipe(u, d[0], false);
            int idx, l = MIN(n - 1, USB_PKT);
            if (!p || p->rxcnt >= USB_RXQ) {
                usb_tx(m, 0x82, d[0], NULL, 0);     /* nobody listens: STALL */
                break;
            }
            idx = (p->rxhead + p->rxcnt) % USB_RXQ;
            memcpy(p->rxq[idx], d + 1, l);
            p->rxl[idx] = l;
            if (p->rxcnt++ == 0) {
                p->rxpos = 0;
            }
            u->brdysts |= 1 << usb_pipe_idx(u, p);
            usb_update_irq(m);
        }
        break;
    case 0x04:                                  /* IN request */
        if (n >= 1) {
            UsbPipe *p = usb_find_pipe(u, d[0], true);
            if (!p) {
                usb_tx(m, 0x82, d[0], NULL, 0);
                break;
            }
            p->in_req++;
            usb_try_send(m, p);
        }
        break;
    }
}

static int usb_can_read(void *opaque) { return 1; }

static void usb_rx(void *opaque, const uint8_t *buf, int size)
{
    ExwordMachine *m = opaque;
    UsbDev *u = m->usb;
    static uint8_t frame[3 + 1 + USB_PKT + 16];
    static int have, need = 3;

    for (int i = 0; i < size; i++) {
        frame[have++] = buf[i];
        if (have == 3) {
            need = 3 + ((frame[1] << 8) | frame[2]);
        }
        if (have >= 3 && have == need) {
            usb_host_pkt(m, frame[0], frame + 3, need - 3);
            have = 0; need = 3;
        }
        if (have >= (int)sizeof(frame)) {
            have = 0; need = 3;
        }
    }
    (void)u;
}

static void usb_event(void *opaque, QEMUChrEvent ev)
{
    ExwordMachine *m = opaque;
    UsbDev *u = m->usb;

    if (ev == CHR_EVENT_OPENED || ev == CHR_EVENT_CLOSED) {
        u->vbus = ev == CHR_EVENT_OPENED;
        u->intsts0 |= UI_VBINT;
        usb_update_irq(m);
    }
}

static UsbPipe *usb_fifo_pipe(UsbDev *u, int port)
{
    return &u->pipe[u->fifosel[port] & 0xf];
}

static uint16_t usb_ctr_read(ExwordMachine *m, UsbPipe *p)
{
    UsbDev *u = m->usb;
    int idx = usb_pipe_idx(u, p);
    bool tx = idx ? !!(p->cfg & 0x10) : !!(u->fifosel[0] & 0x20);
    uint16_t v = p->ctr & 0x7fff;

    if (tx ? p->txcnt < USB_RXQ : p->rxcnt > 0) {
        v |= 0x8000;                    /* BSTS */
    }
    return v;
}

static uint16_t usb_fifoctr_read(ExwordMachine *m, int port)
{
    UsbDev *u = m->usb;
    UsbPipe *p = usb_fifo_pipe(u, port);
    int idx = usb_pipe_idx(u, p);
    bool tx = port == 0 && idx == 0 ? !!(u->fifosel[0] & 0x20) : (idx ? !!(p->cfg & 0x10) : false);
    uint16_t v = 0;

    if (tx) {
        if (p->txcnt < USB_RXQ) {
            v |= 0x2000;                /* FRDY: buffer free */
        }
        v |= p->txlen & 0xfff;
    } else if (p->rxcnt > 0) {
        v |= 0x2000 | ((p->rxl[p->rxhead] - p->rxpos) & 0xfff);
    }
    return v;
}

static void usb_commit(ExwordMachine *m, UsbPipe *p)
{
    int idx;

    if (p->txcnt >= USB_RXQ) {
        return;
    }
    idx = (p->txhead + p->txcnt) % USB_RXQ;
    memcpy(p->txq[idx], p->tx, p->txlen);
    p->txql[idx] = p->txlen;
    p->txlen = 0;
    p->txcnt++;
    m->usb->bempsts &= ~(1 << usb_pipe_idx(m->usb, p));
    usb_try_send(m, p);
}

static void usb_rx_pop(ExwordMachine *m, UsbPipe *p)
{
    UsbDev *u = m->usb;

    p->rxhead = (p->rxhead + 1) % USB_RXQ;
    p->rxcnt--;
    p->rxpos = 0;
    if (p->rxcnt) {
        u->brdysts |= 1 << usb_pipe_idx(u, p);
    }
    usb_update_irq(m);
}

static uint64_t usb_fifo_read(ExwordMachine *m, int port, unsigned size)
{
    UsbDev *u = m->usb;
    UsbPipe *p = usb_fifo_pipe(u, port);
    bool big = u->fifosel[port] & 0x100;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        uint8_t b = 0;
        if (p->rxcnt > 0 && p->rxpos < p->rxl[p->rxhead]) {
            b = p->rxq[p->rxhead][p->rxpos++];
        }
        v |= (uint64_t)b << (big ? 8 * (size - 1 - i) : 8 * i);
    }
    if (p->rxcnt > 0 && p->rxpos >= p->rxl[p->rxhead]) {
        usb_rx_pop(m, p);
    }
    return v;
}

static void usb_fifo_write(ExwordMachine *m, int port, uint64_t v, unsigned size)
{
    UsbDev *u = m->usb;
    UsbPipe *p = usb_fifo_pipe(u, port);
    bool big = u->fifosel[port] & 0x100;
    int idx = usb_pipe_idx(u, p);
    int maxp = idx ? (p->maxp & 0x7ff) : (u->dcpmaxp & 0x7f);

    if (!maxp) {
        maxp = 64;
    }
    for (unsigned i = 0; i < size; i++) {
        uint8_t b = v >> (big ? 8 * (size - 1 - i) : 8 * i);
        if (p->txlen < USB_PKT) {
            p->tx[p->txlen++] = b;
        }
    }
    if (p->txlen >= maxp) {
        usb_commit(m, p);                       /* full packet goes out by itself */
    }
}

static uint64_t usb_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    UsbDev *u = m->usb;
    uint16_t v = 0;

    if (off >= 0x14 && off < 0x20) {
        return usb_fifo_read(m, (off - 0x14) / 4, size);
    }
    switch (off) {
    case 0x00: v = u->syscfg; break;
    case 0x02: v = u->buswait; break;
    case 0x04: v = (u->vbus && (u->syscfg & 0x10)) ? 1 : 0; break;
    case 0x08: v = u->dvsq >= 1 ? 3 : 0; break;
    case 0x20: v = u->fifosel[0]; break;
    case 0x22: v = usb_fifoctr_read(m, 0); break;
    case 0x28: v = u->fifosel[1]; break;
    case 0x2a: v = usb_fifoctr_read(m, 1); break;
    case 0x2c: v = u->fifosel[2]; break;
    case 0x2e: v = usb_fifoctr_read(m, 2); break;
    case 0x30: v = u->intenb0; break;
    case 0x32: v = u->intenb1; break;
    case 0x36: v = u->brdyenb; break;
    case 0x38: v = u->nrdyenb; break;
    case 0x3a: v = u->bempenb; break;
    case 0x3c: v = u->sofcfg; break;
    case 0x40:
        v = u->intsts0 & (UI_VBINT | UI_DVST | UI_CTRT | UI_VALID);
        v |= (u->vbus ? UI_VBSTS : 0) | (u->dvsq << 4) | u->ctsq;
        if (u->bempsts & u->bempenb) { v |= UI_BEMP; }
        if (u->nrdysts & u->nrdyenb) { v |= UI_NRDY; }
        if (u->brdysts & u->brdyenb) { v |= UI_BRDY; }
        break;
    case 0x46: v = u->brdysts; break;
    case 0x48: v = u->nrdysts; break;
    case 0x4a: v = u->bempsts; break;
    case 0x50: v = u->usbaddr; break;
    case 0x54: v = u->usbreq; break;
    case 0x56: v = u->usbval; break;
    case 0x58: v = u->usbindx; break;
    case 0x5a: v = u->usbleng; break;
    case 0x5c: v = u->dcpcfg; break;
    case 0x5e: v = u->dcpmaxp; break;
    case 0x60: v = usb_ctr_read(m, &u->pipe[0]) | (u->ccpl_done ? 4 : 0); break;
    case 0x64: v = u->pipesel; break;
    case 0x68: v = u->pipesel ? u->pipe[u->pipesel & 0xf].cfg : 0; break;
    case 0x6a: v = u->pipesel ? u->pipe[u->pipesel & 0xf].buf : 0; break;
    case 0x6c: v = u->pipesel ? u->pipe[u->pipesel & 0xf].maxp : 0; break;
    case 0x6e: v = u->pipesel ? u->pipe[u->pipesel & 0xf].peri : 0; break;
    case 0x70 ... 0x80:
        v = usb_ctr_read(m, &u->pipe[1 + (off - 0x70) / 2]);
        break;
    case 0xc2: v = u->reg_c2; break;
    default:
        return size == 1 ? u->latch[off & 0xff] : 0;
    }
    if (size == 1) {
        return (off & 1) ? v & 0xff : v >> 8;
    }
    return v;
}

static void usb_pipe_ctr_write(ExwordMachine *m, UsbPipe *p, uint16_t v)
{
    uint16_t old = p->ctr;
    int idx = usb_pipe_idx(m->usb, p);

    if (v & 0x0200) {                           /* ACLRM: flush pipe buffers */
        p->rxcnt = p->rxhead = p->rxpos = 0;
        p->txlen = 0; p->txcnt = p->txhead = 0;
        m->usb->brdysts &= ~(1 << idx);
    }
    p->ctr = (old & ~0x00c3) | (v & 0x0003);    /* PID kept, other bits are strobes */
    if ((p->ctr & 3) == 1) {
        usb_try_send(m, p);
    }
}

static void usb_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    UsbDev *u = m->usb;

    if (off >= 0x14 && off < 0x20) {
        usb_fifo_write(m, (off - 0x14) / 4, v, size);
        return;
    }
    if (size == 1) {                            /* byte access: keep it simple */
        u->latch[off & 0xff] = v;
        return;
    }
    switch (off) {
    case 0x00: u->syscfg = v; usb_update_irq(m); break;
    case 0x02: u->buswait = v; break;
    case 0x20: u->fifosel[0] = v; break;
    case 0x22: {
        UsbPipe *p = usb_fifo_pipe(u, 0);
        if (v & 0x8000) { usb_commit(m, p); }
        if (v & 0x4000) { p->txlen = 0; if (p->rxcnt) { usb_rx_pop(m, p); } }
        break;
    }
    case 0x28: u->fifosel[1] = v; break;
    case 0x2a: {
        UsbPipe *p = usb_fifo_pipe(u, 1);
        if (v & 0x8000) { usb_commit(m, p); }
        if (v & 0x4000) { p->txlen = 0; if (p->rxcnt) { usb_rx_pop(m, p); } }
        break;
    }
    case 0x2c: u->fifosel[2] = v; break;
    case 0x2e: {
        UsbPipe *p = usb_fifo_pipe(u, 2);
        if (v & 0x8000) { usb_commit(m, p); }
        if (v & 0x4000) { p->txlen = 0; if (p->rxcnt) { usb_rx_pop(m, p); } }
        break;
    }
    case 0x30: u->intenb0 = v; usb_update_irq(m); break;
    case 0x32: u->intenb1 = v; break;
    case 0x36: u->brdyenb = v; usb_update_irq(m); break;
    case 0x38: u->nrdyenb = v; break;
    case 0x3a: u->bempenb = v; usb_update_irq(m); break;
    case 0x3c: u->sofcfg = v; break;
    case 0x40:                                  /* write 0 to clear */
        u->intsts0 &= v | ~(UI_VBINT | UI_DVST | UI_CTRT | UI_VALID);
        usb_update_irq(m);
        break;
    case 0x46: u->brdysts &= v; usb_update_irq(m); break;
    case 0x48: u->nrdysts &= v; break;
    case 0x4a: u->bempsts &= v; usb_update_irq(m); break;
    case 0x5c: u->dcpcfg = v; break;
    case 0x5e: u->dcpmaxp = v; break;
    case 0x60:
        usb_pipe_ctr_write(m, &u->pipe[0], v);
        if ((v & 4) && !u->ccpl_done) {         /* CCPL: request finished */
            UsbPipe *p = &u->pipe[0];
            u->ccpl_done = true;
            if ((u->usbreq & 0xff) == 0x00 && (u->usbreq >> 8) == 0x09 &&
                (p->ctr & 3) == 1) {            /* SET_CONFIGURATION */
                usb_dvst(m, u->usbval ? 3 : 2);
            }
            u->ack_stall = (p->ctr & 3) == 2;
            if ((u->usbreq & 0x80) && u->usbleng && !u->ack_stall) {
                u->ack_pending = true;          /* status stage after the data */
            } else {
                usb_tx(m, u->ack_stall ? 0x82 : 0x83, 0, NULL, 0);
            }
            usb_try_send(m, p);
        }
        break;
    case 0x64: u->pipesel = v & 0xf; break;
    case 0x68: if (u->pipesel) { u->pipe[u->pipesel].cfg = v; } break;
    case 0x6a: if (u->pipesel) { u->pipe[u->pipesel].buf = v; } break;
    case 0x6c: if (u->pipesel) { u->pipe[u->pipesel].maxp = v; } break;
    case 0x6e: if (u->pipesel) { u->pipe[u->pipesel].peri = v; } break;
    case 0x70 ... 0x80:
        usb_pipe_ctr_write(m, &u->pipe[1 + (off - 0x70) / 2], v);
        break;
    case 0xc2: u->reg_c2 = v; break;
    default: break;
    }
}

static const MemoryRegionOps usb_ops = {
    .read = usb_read, .write = usb_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

static uint64_t unimp_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    qemu_log_mask(LOG_UNIMP, "exword: unimplemented read  [%08x] size=%u pc=%08x\n",
                  (unsigned)(0x04000000 + off), size, m->env->pc);
    return 0;
}

static void unimp_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    qemu_log_mask(LOG_UNIMP, "exword: unimplemented write [%08x]=%x size=%u pc=%08x\n",
                  (unsigned)(0x04000000 + off), (unsigned)v, size, m->env->pc);
}

static const MemoryRegionOps unimp_ops = {
    .read = unimp_read, .write = unimp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 8,
};

/* ------------------------------------------------------------------ */
/* Machine                                                             */
/* ------------------------------------------------------------------ */

static void load_into(MemoryRegion *mr, const char *dir, const char *name)
{
    gchar *path = g_build_filename(dir, name, NULL);
    gchar *data = NULL;
    gsize len = 0;

    if (g_file_get_contents(path, &data, &len, NULL)) {
        len = MIN(len, memory_region_size(mr));
        memcpy(memory_region_get_ram_ptr(mr), data, len);
        g_free(data);
    } else {
        warn_report("exword: could not load %s", path);
    }
    g_free(path);
}

static void add_ram(ExwordMachine *m, MemoryRegion *mr, const char *name,
                    hwaddr base, uint64_t size)
{
    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

static void add_io(ExwordMachine *m, MemoryRegion *mr, const MemoryRegionOps *ops,
                   const char *name, hwaddr base, uint64_t size, int prio)
{
    memory_region_init_io(mr, NULL, ops, m, name, size);
    memory_region_add_subregion_overlap(get_system_memory(), base, mr, prio);
}

static uint64_t exword_elf_xlate(void *opaque, uint64_t addr)
{
    return addr & 0x1fffffff;
}

/* FSI-A sample delivery. The producer is the SH4 vCPU callback; the
 * consumer is QEMU's audio callback. Only the latter invokes AUD_write().
 * Samples remain in a bounded queue until the selected backend accepts them. */
#ifdef CONFIG_PLUGIN
static bool exword_fsi_enqueue(void *opaque, unsigned rate, unsigned channels,
                               const uint32_t *samples)
{
    ExwordMachine *m = opaque;
    if (rate != m->fsi_sample_rate || channels != 2)
        return false;

    g_mutex_lock(&m->fsi_lock);
    if (m->fsi_count == FSI_AUDIO_QUEUE_FRAMES) {
        g_mutex_unlock(&m->fsi_lock);
        return false;
    }
    unsigned tail = (m->fsi_head + m->fsi_count) % FSI_AUDIO_QUEUE_FRAMES;
    /* 24-bit signed PCM -> signed 32-bit PCM, preserving all sample bits. */
    m->fsi_pcm[2 * tail] = (samples[0] & 0xffffffu) << 8;
    m->fsi_pcm[2 * tail + 1] = (samples[1] & 0xffffffu) << 8;
    m->fsi_count++;
    g_mutex_unlock(&m->fsi_lock);
    return true;
}

static void exword_fsi_audio_callback(void *opaque, int avail)
{
    ExwordMachine *m = opaque;
    const unsigned frame_bytes = 2 * sizeof(*m->fsi_pcm);
    g_mutex_lock(&m->fsi_lock);
    while (avail >= frame_bytes && m->fsi_count) {
        unsigned frames = MIN(m->fsi_count, FSI_AUDIO_QUEUE_FRAMES - m->fsi_head);
        frames = MIN(frames, avail / frame_bytes);
        size_t written = AUD_write(m->fsi_voice, m->fsi_pcm + 2 * m->fsi_head,
                                   frames * frame_bytes);
        unsigned consumed = written / frame_bytes;
        if (!consumed)
            break;
        m->fsi_head = (m->fsi_head + consumed) % FSI_AUDIO_QUEUE_FRAMES;
        m->fsi_count -= consumed;
        avail -= consumed * frame_bytes;
    }
    g_mutex_unlock(&m->fsi_lock);
}
#endif

static void exword_fsi_audio_init(ExwordMachine *m)
{
    if (!m->fsi_audiodev)
        return;
#ifdef CONFIG_PLUGIN
    if (m->cp || m->fsi_sample_rate > 192000 ||
        (m->fsi_sample_rate && m->fsi_sample_rate < 8000)) {
        error_report("exword: invalid FSI audio board or rate");
        exit(1);
    }
    if (!m->fsi_sample_rate)
        m->fsi_sample_rate = 16000;
    m->fsi_card.state = audio_state_by_name(m->fsi_audiodev, &error_fatal);
    if (!AUD_register_card("Exword FSI-A", &m->fsi_card, &error_fatal))
        exit(1);
    audsettings settings = {
        .freq = m->fsi_sample_rate,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S32,
        .endianness = AUDIO_HOST_ENDIANNESS,
    };
    g_mutex_init(&m->fsi_lock);
    m->fsi_pcm = g_new0(uint32_t, FSI_AUDIO_QUEUE_FRAMES * 2);
    m->fsi_voice = AUD_open_out(&m->fsi_card, NULL, "FSI-A", m,
                                exword_fsi_audio_callback, &settings);
    if (!m->fsi_voice) {
        error_report("exword: cannot open FSI audio voice");
        exit(1);
    }
    qemu_plugin_set_exword_fsi_sink(exword_fsi_enqueue, m);
    AUD_set_active_out(m->fsi_voice, 1);
#else
    error_report("exword: FSI audio requires the SPU2 plugin build");
    exit(1);
#endif
}

static void exword_reset(void *opaque)
{
    ExwordMachine *m = opaque;

    if (m->fsi_pcm) {
        g_mutex_lock(&m->fsi_lock);
        m->fsi_head = m->fsi_count = 0;
        g_mutex_unlock(&m->fsi_lock);
    }
    if (m->scif_tx_timer) timer_del(m->scif_tx_timer);
    m->scif_ntx=0;
    m->scif_nrx=0;
    m->scscr=m->scfcr=m->scsmr=m->sclsr=0;
    m->scfsr=FS_TEND|FS_TDFE;
    m->scif_irq=false;
    m->scif_tdfe_ack=false;
    m->scif_tx_deadline=0;
    m->scif_dma_tx_bytes=0;
    memset(m->dchcr,0,sizeof(m->dchcr));
    memset(m->dmars,0,sizeof(m->dmars));
    m->dmaor=0;
    cpu_reset(m->cs);
    m->env->intc_handle = m;
    m->env->intc_vector_cb = exword_vector_cb;
    m->env->btu.ctl[1] = BTU_SIGNATURE;
    if (m->have_kernel) {
        cpu_write_sr(m->env, 0x400000f0);   /* MD=1, BL=0, RB=0, IMASK=15 */
        m->env->pc = m->entry;
    }
}

static void exword_init(MachineState *machine)
{
    ExwordMachine *m = EXWORD_MACHINE(machine);
    MemoryRegion *sys = get_system_memory();
    SuperHCPU *cpu;
    gchar *romfile = NULL;
    uint64_t nor_size;
    int i;
    static const struct { hwaddr base; uint64_t size; const char *name; } lat[] = {
        { 0x044c0000, 0x30, "extclk" },
        { 0x04520000, 0x100, "wdt" }, 
        { 0xfe2ffc00, 0x400, "spu2-dsp0" }, { 0xfe3c0000, 0x300, "fsi" },
        { 0xfe3ffd00, 0x300, "spu2-dsp1" }, { 0xfec10000, 0x6000, "bsc" },
        { 0xff000040, 0x20, "cpu-ctl2" }, { 0x04150000, 0x100, "cpg" },
        { 0x04180000, 0x100, "pm-misc" },
    };

    g_m = m;
    cpu = SUPERH_CPU(cpu_create(machine->cpu_type));
    m->env = &cpu->env;
    m->env->features |= SH_FEATURE_DSP;
    m->cs = CPU(cpu);
    if (m->cp) {
        m->gw = CP_GW; m->gh = CP_GH; m->vx = CP_VX; m->vy = 0;
        m->vw = CP_VW; m->vh = CP_VH; m->rot = false;
        m->tc_wr[0x68] = 0x42;
    } else {
        m->gw = LCD_W; m->gh = GRAM_H; m->vx = 0; m->vy = LCD_YOFF;
        m->vw = LCD_W; m->vh = LCD_H; m->rot = true;
    }
    m->gram = g_new0(uint32_t, m->gw * m->gh);

    /* memory */
    if (!m->nor_mb) {
        m->nor_mb = m->cp ? 64 : 32;     /* fx-CP400 has a 64 MiB NOR */
    }
    if (!m->fls0_off_set) {
        m->fls0_off = 0x1A20000;
    }
    if (m->nor_mb != 32 && m->nor_mb != 64) {
        error_report("exword: nor-size must be 32 or 64 (MiB)");
        exit(1);
    }
    nor_size = (uint64_t)m->nor_mb * MiB;
    if (m->nor_path) {
        /* AMD/Spansion CFI NOR (S29GL256S 32 MiB / S29GL512S 64 MiB):
         * real command cycles, programs and erases are written back */
        QDict *nopts = qdict_new();
        Error *nerr = NULL;
        BlockBackend *nblk;

        qdict_put_str(nopts, "driver", "raw");
        nblk = blk_new_open(m->nor_path, NULL, nopts, BDRV_O_RDWR, &nerr);
        if (!nblk) {
            error_report_err(nerr);
            exit(1);
        }
        blk_set_perm(nblk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, &error_abort);
        if (blk_getlength(nblk) != (int64_t)nor_size) {
            error_report("exword: nor image %s must be exactly %u MiB",
                         m->nor_path, m->nor_mb);
            exit(1);
        }
        pflash_cfi02_register(0, "exword.nor", nor_size, nblk, 128 * KiB, 1, 2,
                              0x0001, 0x227e, 0x2222, 0x2201, 0x555, 0x2aa, 1);
    } else {
        memory_region_init_ram(&m->rom_mr, NULL, "exword.rom", nor_size,
                               &error_fatal);
        memory_region_add_subregion(sys, 0, &m->rom_mr);
    }
    add_ram(m, &m->ram, "exword.ram", 0x0c000000, 16 * MiB);
    add_ram(m, &m->rsram, "exword.rsram", 0xfd800000, 0x10000);
    add_ram(m, &m->xram, "exword.dspxram", 0xe5000000, 0x10000);
    add_ram(m, &m->yram, "exword.dspyram", 0xe5010000, 0x10000);
    add_ram(m, &m->ilram, "exword.ilram", 0xe5200000, 0x4000);
    add_ram(m, &m->icarr, "exword.icache", 0xf4000000, 16 * MiB);
    add_ram(m, &m->ocarr, "exword.ocache", 0xf5000000, 16 * MiB);
    add_ram(m, &m->dsp0[0], "dsp0.prog", 0xfe200000, 0x28000);
    add_ram(m, &m->dsp0[1], "dsp0.x", 0xfe240000, 0x38000);
    add_ram(m, &m->dsp0[2], "dsp0.y", 0xfe280000, 0xc000);
    add_ram(m, &m->dsp1[0], "dsp1.prog", 0xfe300000, 0x28000);
    add_ram(m, &m->dsp1[1], "dsp1.x", 0xfe340000, 0x38000);
    add_ram(m, &m->dsp1[2], "dsp1.y", 0xfe380000, 0xc000);
    for (i = 0; i < ARRAY_SIZE(lat); i++) {
        memory_region_init_ram(&m->lat[i], NULL, lat[i].name, lat[i].size,
                               &error_fatal);
        memory_region_add_subregion_overlap(sys, lat[i].base, &m->lat[i], 1);
    }

    /* firmware images */
    if (m->rom) {
        romfile = g_strdup(m->rom);
    } else if (m->dump) {
        romfile = g_build_filename(m->dump, "ROM32A.BIN", NULL);
    }
    if (romfile && m->nor_path) {
        warn_report("exword: rom=/dump= ROM ignored, nor= image is the flash content");
        g_free(romfile);
        romfile = NULL;
    }
    if (romfile) {
        gchar *d = NULL; gsize l = 0;
        if (g_file_get_contents(romfile, &d, &l, NULL)) {
            memcpy(memory_region_get_ram_ptr(&m->rom_mr), d,
                   MIN(l, nor_size));
            g_free(d);
        } else {
            error_report("exword: cannot read ROM %s", romfile);
            exit(1);
        }
        g_free(romfile);
    }
    if (m->fls0_path) {
        gchar *d = NULL; gsize l = 0;

        if (m->nor_path) {
            error_report("exword: fls0= overlays the RAM-backed NOR only; "
                         "build the flash image with exword/tools/mkflash.py");
            exit(1);
        }
        if (!g_file_get_contents(m->fls0_path, &d, &l, NULL)) {
            error_report("exword: cannot read fls0 image %s", m->fls0_path);
            exit(1);
        }
        if (m->fls0_off + l > nor_size) {
            error_report("exword: fls0 image (%zu bytes at 0x%" PRIx64
                         ") does not fit the %u MiB NOR", (size_t)l,
                         m->fls0_off, m->nor_mb);
            exit(1);
        }
        memcpy((uint8_t *)memory_region_get_ram_ptr(&m->rom_mr) + m->fls0_off,
               d, l);
        g_free(d);
    }
    if (m->fsmirror_dir) {
        gchar *ovl = m->fsmirror_overlay ? g_strdup(m->fsmirror_overlay)
                                         : g_build_filename(m->fsmirror_dir, "_overlay", NULL);

        if (m->nor_path) {
            error_report("exword: fsmirror= needs the RAM-backed ROM, not nor=");
            exit(1);
        }
        if (!exw_fsmirror_install(sys, memory_region_get_ram_ptr(&m->rom_mr), nor_size,
                                  m->fsmirror_dir, ovl, &error_fatal)) {
            exit(1);
        }
        g_free(ovl);
    }
    if (m->dump) {
        load_into(&m->ram, m->dump, "RAM16A.BIN");
        load_into(&m->rsram, m->dump, "RS64KA.BIN");
        load_into(&m->xram, m->dump, "XRAM8A.BIN");
        load_into(&m->yram, m->dump, "YRAM8A.BIN");
        load_into(&m->ilram, m->dump, "IL16KA.BIN");
    }

    if (machine->kernel_filename) {
        uint64_t entry = 0;
        ssize_t sz = load_elf(machine->kernel_filename, NULL, exword_elf_xlate,
                              NULL, &entry, NULL, NULL, NULL,
                              ELFDATA2MSB, EM_SH, 1, 0);
        if (sz < 0) {
            error_report("exword: could not load ELF %s",
                         machine->kernel_filename);
            exit(1);
        }
        m->have_kernel = true;
        m->entry = entry;
    }

    /* peripherals */
    add_io(m, &m->io_unimp, &unimp_ops, "exword.unimp", 0x04000000,
           16 * MiB, -10);
    add_io(m, &m->io_intc, &intc_ops, "exword.intc", 0x04080000, 0x100, 5);
    add_io(m, &m->io_ext, &ext_ops, "exword.extirq", 0x04140000, 0x100, 5);
    add_io(m, &m->io_tmu, &tmu_ops, "exword.tmu", 0x04490000, 0x30, 5);
    add_io(m, &m->io_cmt, &cmt_ops, "exword.cmt", 0x044a0000, 0x100, 5);
    add_io(m, &m->io_ubc, &ubc_ops, "exword.ubc", 0xff200000, 0x1000, 5);
    add_io(m, &m->io_scif, &scif_ops, "exword.scif", 0x04410000, 0x30, 5);
    add_io(m, &m->io_btu, &btu_ops, "exword.btu", 0xff280000, 0x100, 5);
    m->scfsr = FS_TEND | FS_TDFE;
    m->scif_tx_timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,scif_tx_cb,m);
    if (serial_hd(1)) {
        qemu_chr_fe_init(&m->scif_dma_chr,serial_hd(1),&error_abort);
        m->scif_dma_capture=true;
    }
    if (serial_hd(0)) {
        qemu_chr_fe_init(&m->scif_chr, serial_hd(0), &error_abort);
        qemu_chr_fe_set_handlers(&m->scif_chr, scif_can_read, scif_rx, NULL,
                                 NULL, m, NULL, true);
    }
    m->usb = g_new0(UsbDev, 1);
    add_io(m, &m->io_usb, &usb_ops, "exword.usb", 0x04d80000, 0x100, 5);
    if (m->usb_chr_id) {
        Chardev *c = qemu_chr_find(m->usb_chr_id);
        if (!c) {
            error_report("exword: usb chardev '%s' not found", m->usb_chr_id);
            exit(1);
        }
        qemu_chr_fe_init(&m->usb_chr, c, &error_abort);
        qemu_chr_fe_set_handlers(&m->usb_chr, usb_can_read, usb_rx, usb_event,
                                 NULL, m, NULL, true);
    }
    m->env->btu_present = m->btu;
    add_io(m, &m->io_i2c, &i2c_ops, "exword.i2c", 0x04470000, 0x20, 5);
    add_io(m, &m->io_port, &port_ops, "exword.port", 0x04050000, 0x200, 5);
    add_io(m, &m->io_lcd, &lcd_ops, "exword.lcd", 0x14000000, 0x20, 5);
    for (i = 0; i < 2; i++) {
        memory_region_init_io(&m->io_spu[i], NULL, &spu_ops, m->spu[i],
                              "exword.spu", 0x200);
        memory_region_add_subregion_overlap(sys, 0xfe2ffd00 + i * 0x100000,
                                            &m->io_spu[i], 5);
    }
    memory_region_init_ram(&m->eccu, NULL, "exword.eccu", 0x2000, &error_fatal);
    memory_region_add_subregion_overlap(sys, 0xfd000000, &m->eccu, 1);
    add_io(m, &m->io_flctl, &fl_ops, "exword.flctl", 0x04cc0000, 0x1100, 5);
    for (i = 0x20; i < 0x24; i++) {
        m->fl[i] = 0x03ff03ff;
    }
    if (m->nand_path) {
        QDict *opts = qdict_new();
        Error *err = NULL;

        qdict_put_str(opts, "driver", "raw");
        m->nand_blk = blk_new_open(m->nand_path, NULL, opts, BDRV_O_RDWR, &err);
        if (!m->nand_blk) {
            error_report_err(err);
            exit(1);
        }
        blk_set_perm(m->nand_blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, &error_abort);
        if (!m->nand_class) {
            m->nand_class = 5;          /* A8500 value seen in RS RAM */
        }
        if (!m->nand_spb) {
            m->nand_spb = 1024;         /* A8500 RS RAM 0xFD800F78 */
        }
        if (!m->nand_id) {
            m->nand_id = 0xecda109544ULL;   /* Samsung K9F2G08U0x-like */
        }
    }
    add_io(m, &m->io_cmod, &cmod_ops, "exword.cmod2a", 0x04cd0000, 0x68, 5);
    add_io(m, &m->io_sdhi, &sd_ops, "exword.sdhi", 0x04cf0000, 0x100, 5);
    if (m->sd_path) {
        QDict *opts = qdict_new();
        Error *err = NULL;

        qdict_put_str(opts, "driver", "raw");
        m->sd_blk = blk_new_open(m->sd_path, NULL, opts,
                                 BDRV_O_RDWR | (m->sd_ro ? BDRV_O_SNAPSHOT : 0),
                                 &err);
        if (!m->sd_blk) {
            error_report_err(err);
            exit(1);
        }
        blk_set_perm(m->sd_blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, &error_abort);
    } else {
        DriveInfo *di = drive_get(IF_SD, 0, 0);

        if (di) {
            m->sd_blk = blk_by_legacy_dinfo(di);
            blk_set_perm(m->sd_blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, &error_abort);
        }
    }
    sd_reset(m);
    add_io(m, &m->io_adc, &adc_ops, "exword.adc", 0x04610080, 0x10, 5);
    m->adc_vin[0] = m->adc_vin[1] = 1.65f;
    m->adc_vin[2] = 2.9f;
    m->adc_vin[3] = 0.4f;
    add_io(m, &m->io_rtct, &rtct_ops, "exword.rtct", 0x044d0000, 0x100, 5);
    for (i = 0; i < 6; i++) {
        static const int ri[6] = { INTR_RTMU0, INTR_RTMU1, INTR_RTMU2,
                                   INTR_RTMU3, INTR_RTMU4, INTR_RTMU5 };
        TmuCh *c = &m->rtct[i];
        c->m = m;
        c->idx = i;
        c->intr = ri[i];
        c->fixed_ns = 30518;
        c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tmu_cb, c);
    }
    add_io(m, &m->io_dma, &dma_ops, "exword.dma", 0xfe008020, 0x140, 5);
    add_io(m, &m->io_dmars, &dmars_ops, "exword.dmars", 0xfe009000, 12, 5);
    add_io(m, &m->io_key, &key_ops, "exword.keysc", 0x044b0000, 0x20, 5);
    m->key_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, key_cb, m);
    timer_mod(m->key_timer, 20000000);
    add_io(m, &m->io_rtc, &rtc_ops, "exword.rtc", 0x0413fec0, 0x40, 5);
    m->rcr2 = 0x09;
    m->rtc_base_us = g_get_real_time();
    m->rtc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtc_cb, m);
    m->rtc_carry_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtc_carry_cb, m);
    rtc_carry_arm(m);
    add_io(m, &m->io_ccn, &ccn_ops, "exword.ccn", 0x1f000000, 0x100, 5);
    memory_region_init_alias(&m->io_ccn_alias, NULL, "exword.ccn-alias",
                             &m->io_ccn, 0, 0x100);
    memory_region_add_subregion(sys, 0xff000000, &m->io_ccn_alias);
    add_io(m, &m->io_cpuopm, &cpuopm_ops, "exword.cpuopm", 0xff2f0000, 4, 5);

    for (i = 0; i < 3; i++) {
        TmuCh *c = &m->tmu[i];
        c->m = m;
        c->idx = i;
        c->intr = INTR_TMU0 + i;
        c->tcor = c->tcnt = 0xffffffff;
        c->tpsc = i == 2 ? 3 : 0;
        c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tmu_cb, c);
    }
    m->tmu[0].tcnt = m->tmu[1].tcnt = 0xffffffff;
    m->tmu[2].running = !m->have_kernel;
    m->tmu[2].last_ns = 0;
    tmu_resched(&m->tmu[2]);
    m->cmt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cmt_cb, m);
    m->i2c_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2c_cb, m);
    m->scl = m->sda = true;
    m->cmcsr = 0x0004;

    m->con = graphic_console_init(NULL, 0, &exword_gfx_ops, m);
    qemu_console_resize(m->con, m->vw, m->vh);
    qemu_input_handler_register(NULL, &exword_input);

    exword_fsi_audio_init(m);
    qemu_register_reset(exword_reset, m);
    exword_reset(m);
}

static char *exword_get_dump(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->dump);
}

static void exword_set_dump(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->dump);
    EXWORD_MACHINE(obj)->dump = g_strdup(v);
}

static char *exword_get_rom(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->rom);
}

static void exword_set_rom(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->rom);
    EXWORD_MACHINE(obj)->rom = g_strdup(v);
}

static char *exword_get_usb(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->usb_chr_id);
}

static void exword_set_usb(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->usb_chr_id);
    EXWORD_MACHINE(obj)->usb_chr_id = g_strdup(v);
}

static bool exword_get_btu(Object *obj, Error **errp)
{
    return EXWORD_MACHINE(obj)->btu;
}

static void exword_set_btu(Object *obj, bool v, Error **errp)
{
    EXWORD_MACHINE(obj)->btu = v;
}

static char *exword_get_sd(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->sd_path);
}

static void exword_set_sd(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->sd_path);
    EXWORD_MACHINE(obj)->sd_path = g_strdup(v);
}

static char *exword_get_fsmirror(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->fsmirror_dir);
}

static void exword_set_fsmirror(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->fsmirror_dir);
    EXWORD_MACHINE(obj)->fsmirror_dir = g_strdup(v);
}

static char *exword_get_fsmirror_overlay(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->fsmirror_overlay);
}

static void exword_set_fsmirror_overlay(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->fsmirror_overlay);
    EXWORD_MACHINE(obj)->fsmirror_overlay = g_strdup(v);
}

static bool exword_get_sdro(Object *obj, Error **errp)
{
    return EXWORD_MACHINE(obj)->sd_ro;
}

static void exword_set_sdro(Object *obj, bool v, Error **errp)
{
    EXWORD_MACHINE(obj)->sd_ro = v;
}

static char *exword_get_nor(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->nor_path);
}

static void exword_set_nor(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->nor_path);
    EXWORD_MACHINE(obj)->nor_path = g_strdup(v);
}

static char *exword_get_fls0(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->fls0_path);
}

static void exword_set_fls0(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->fls0_path);
    EXWORD_MACHINE(obj)->fls0_path = g_strdup(v);
}

static void exword_get_vram(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    uint64_t val = EXWORD_MACHINE(obj)->vram_addr;

    visit_type_uint64(v, name, &val, errp);
}

static void exword_set_vram(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    visit_type_uint64(v, name, &EXWORD_MACHINE(obj)->vram_addr, errp);
}

static char *exword_get_nand(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->nand_path);
}

static void exword_set_nand(Object *obj, const char *v, Error **errp)
{
    g_free(EXWORD_MACHINE(obj)->nand_path);
    EXWORD_MACHINE(obj)->nand_path = g_strdup(v);
}

static void exword_get_u(Object *obj, Visitor *v, const char *name, void *opaque,
                         Error **errp)
{
    ExwordMachine *m = EXWORD_MACHINE(obj);
    uint64_t val = !strcmp(name, "fls0-offset") ? m->fls0_off :
                   !strcmp(name, "nand-class") ? m->nand_class :
                   !strcmp(name, "nand-spb") ? m->nand_spb :
                   !strcmp(name, "nand-id") ? m->nand_id : m->nor_mb;

    visit_type_uint64(v, name, &val, errp);
}

static void exword_set_u(Object *obj, Visitor *v, const char *name, void *opaque,
                         Error **errp)
{
    ExwordMachine *m = EXWORD_MACHINE(obj);
    uint64_t val;

    if (!visit_type_uint64(v, name, &val, errp)) {
        return;
    }
    if (!strcmp(name, "fls0-offset")) {
        m->fls0_off = val;
        m->fls0_off_set = true;
    } else if (!strcmp(name, "nand-class")) {
        m->nand_class = val;
    } else if (!strcmp(name, "nand-spb")) {
        m->nand_spb = val;
    } else if (!strcmp(name, "nand-id")) {
        m->nand_id = val;
    } else {
        m->nor_mb = val;
    }
}

static bool exword_get_scif_strict(Object *obj, Error **errp)
{
    return EXWORD_MACHINE(obj)->scif_strict;
}
static void exword_set_scif_strict(Object *obj, bool v, Error **errp)
{
    EXWORD_MACHINE(obj)->scif_strict=v;
}

static char *exword_get_fsi_audiodev(Object *obj, Error **errp)
{
    return g_strdup(EXWORD_MACHINE(obj)->fsi_audiodev);
}

static void exword_set_fsi_audiodev(Object *obj, const char *value, Error **errp)
{
    ExwordMachine *m = EXWORD_MACHINE(obj);
    g_free(m->fsi_audiodev);
    m->fsi_audiodev = g_strdup(value);
}

static void exword_get_fsi_rate(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    uint64_t rate = EXWORD_MACHINE(obj)->fsi_sample_rate;
    visit_type_uint64(v, name, &rate, errp);
}

static void exword_set_fsi_rate(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    visit_type_uint64(v, name, &EXWORD_MACHINE(obj)->fsi_sample_rate, errp);
}

static void exword_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Casio EX-word XD-A8500/D6600 (SH7305)";
    mc->init = exword_init;
    mc->default_cpu_type = TYPE_SH7785_CPU;
    mc->default_ram_size = 16 * MiB;
    mc->default_ram_id = "exword.ram.unused";
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "dump", exword_get_dump, exword_set_dump);
    object_class_property_add_str(oc, "rom", exword_get_rom, exword_set_rom);
    object_class_property_add_str(oc, "fsi-audiodev", exword_get_fsi_audiodev,
                                  exword_set_fsi_audiodev);
    object_class_property_set_description(oc, "fsi-audiodev",
        "QEMU audiodev ID for Exword FSI-A playback (requires SPU2 plugin)");
    object_class_property_add(oc, "fsi-sample-rate", "uint64", exword_get_fsi_rate,
                              exword_set_fsi_rate, NULL, NULL);
    object_class_property_add_bool(oc,"scif-strict",exword_get_scif_strict,exword_set_scif_strict);
    object_class_property_set_description(oc,"scif-strict",
        "Ignore CPU TDR writes when TE is off (disable ROM-free debug bypass)");
    object_class_property_add_str(oc, "usbbridge", exword_get_usb, exword_set_usb);
    object_class_property_set_description(oc, "usbbridge",
        "Chardev id that carries the USB host bridge protocol");
    object_class_property_add_str(oc, "nor", exword_get_nor, exword_set_nor);
    object_class_property_set_description(oc, "nor",
        "Raw NOR image (32 or 64 MiB, see nor-size): CFI flash with real command cycles, changes persist");
    object_class_property_add(oc, "nor-size", "uint64", exword_get_u, exword_set_u,
                              NULL, NULL);
    object_class_property_set_description(oc, "nor-size",
        "NOR size in MiB: 32 (EX-word, default) or 64 (fx-CP400 layout)");
    object_class_property_add_str(oc, "fls0", exword_get_fls0, exword_set_fls0);
    object_class_property_set_description(oc, "fls0",
        "Flash storage (Fugue \\fls0) image copied into the NOR at fls0-offset");
    object_class_property_add(oc, "fls0-offset", "uint64", exword_get_u, exword_set_u,
                              NULL, NULL);
    object_class_property_set_description(oc, "fls0-offset",
        "Chip offset of the fls0 overlay (default 0x1A20000, the Fugue volume)");
    object_class_property_add(oc, "vram", "uint64", exword_get_vram, exword_set_vram,
                              NULL, NULL);
    object_class_property_set_description(oc, "vram",
        "classpad: scan out a 320x528 RGB565 big-endian framebuffer from this "
        "physical address (e.g. 0x0c000000) instead of the LCD controller");
    object_class_property_add_str(oc, "nand", exword_get_nand, exword_set_nand);
    object_class_property_set_description(oc, "nand",
        "Raw NAND image behind FLCTL: linear 528-byte sectors (512 main + 16 spare)");
    object_class_property_add(oc, "nand-class", "uint64", exword_get_u, exword_set_u,
                              NULL, NULL);
    object_class_property_set_description(oc, "nand-class",
        "FLADR encoding class: 5 (A8500: 8 sectors/page), 6 (16/page) or 4 (4/page)");
    object_class_property_add(oc, "nand-spb", "uint64", exword_get_u, exword_set_u,
                              NULL, NULL);
    object_class_property_set_description(oc, "nand-spb",
        "512+16 byte sectors per erase block (A8500 1024, D6600 snapshot 2048)");
    object_class_property_add(oc, "nand-id", "uint64", exword_get_u, exword_set_u,
                              NULL, NULL);
    object_class_property_add_str(oc, "sd", exword_get_sd, exword_set_sd);
    object_class_property_set_description(oc, "sd",
        "Raw image file used as the SD card in the SDHI slot");
    object_class_property_add_str(oc, "fsmirror", exword_get_fsmirror, exword_set_fsmirror);
    object_class_property_set_description(
        oc, "fsmirror",
        "Host directory with DRV0/ and DATA0/ served as the \\\\drv0 and "
        "\\\\data0 volumes (XD-A8500 ROM only, no NAND dump needed)");
    object_class_property_add_str(oc, "fsmirror-overlay", exword_get_fsmirror_overlay,
                                  exword_set_fsmirror_overlay);
    object_class_property_set_description(
        oc, "fsmirror-overlay",
        "Directory receiving guest writes to the mirrored volumes "
        "(default: <fsmirror>/_overlay)");
    object_class_property_add_bool(oc, "sd-ro", exword_get_sdro, exword_set_sdro);
    object_class_property_set_description(oc, "sd-ro",
        "Open the SD image as a throw-away snapshot (writes are discarded)");
    object_class_property_add_bool(oc, "btu", exword_get_btu, exword_set_btu);
    object_class_property_set_description(oc, "btu",
        "Decode the SH-Mobile Java BTU hand-off instruction J_JP @Rn");
}

static const TypeInfo exword_type = {
    .name = TYPE_EXWORD_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(ExwordMachine),
    .class_init = exword_class_init,
};

static void classpad_instance_init(Object *obj)
{
    EXWORD_MACHINE(obj)->cp = true;
}

static void classpad_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Casio fx-CP400 / ClassPad II (SH7305, HH3 apps)";
}

static const TypeInfo classpad_type = {
    .name = TYPE_CLASSPAD_MACHINE,
    .parent = TYPE_EXWORD_MACHINE,
    .instance_init = classpad_instance_init,
    .class_init = classpad_class_init,
};

static void exword_register_types(void)
{
    type_register_static(&exword_type);
    type_register_static(&classpad_type);
}

type_init(exword_register_types)
