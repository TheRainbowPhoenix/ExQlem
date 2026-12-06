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
#include "exword_intr.h"

#define PCLK_HZ        33000000ULL
#define LCD_W          528
#define LCD_H          320
#define LCD_YOFF       40
#define GRAM_H         (LCD_YOFF + LCD_H + 8)
#define I2C_UNIT_NS    80

#define TYPE_EXWORD_MACHINE MACHINE_TYPE_NAME("exword")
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

struct ExwordMachine {
    MachineState parent_obj;
    char *dump;
    char *rom;
    CPUSH4State *env;
    CPUState *cs;

    MemoryRegion rom_mr, ram, rsram, xram, yram, ilram, icarr, ocarr;
    MemoryRegion dsp0[3], dsp1[3];
    MemoryRegion lat[16];
    MemoryRegion io_intc, io_ext, io_tmu, io_cmt, io_i2c, io_port, io_lcd;
    MemoryRegion io_adc, io_rtct, io_dma, io_key, io_rtc, io_ccn, io_ccn_alias, io_unimp, io_unimp2;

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
    CharBackend scif_chr;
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

    /* Cmod2A, SDHI */
    uint8_t cmod[0x68];
    uint16_t sd[0x80];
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
    uint8_t dma2[16];

    /* KEYSC */
    uint16_t keys[6], key_flags, key_enable, key_last[6];
    uint8_t key_latch[0x20];
    QEMUTimer *key_timer;

    /* RTC */
    uint8_t rcr1, rcr2, rcr3, rsecar, rminar, rhar, rwkar, rdayar, rmonar;
    uint16_t ryrar;
    int64_t rtc_base_us;
    QEMUTimer *rtc_timer;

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

    for (i = 0; i < EXW_NR_INTR && !any; i++) {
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

static int exword_vector_cb(void *opaque, int imask)
{
    ExwordMachine *m = opaque;
    int best = -1, bestp = 0, i;

    for (i = 0; i < EXW_NR_INTR; i++) {
        int p;
        if (intr_masked(m, i) || !intr_req(m, i)) {
            continue;
        }
        p = intr_prio(m, i);
        if (p && p > imask && p > bestp) {
            bestp = p;
            best = i;
        }
    }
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
        if (!m->tmu[2].running) {
            tmu_start(&m->tmu[2], true);   /* clemu: timer 2 always runs */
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
        if (c->unie) {
            /* clemu hack: auto-start and unmask kernel tick channels */
            const ExwIntr *t = &exw_intr_table[c->intr];
            m->imr[t->imr_reg] &= ~(1 << t->imr_shift);
            if (!c->running) {
                c->running = true;
                c->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
            intc_update(m);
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
        if ((v & 0xfe) == 0x90) {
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
    if (m->t_slave == 1) {
        m->t_cmd = v;
        m->t_byte = 0;
    } else if (m->t_slave == 2) {
        m->accel_ptr = v;
    }
    return m->t_slave != 0;
}

static uint8_t slave_read(ExwordMachine *m)
{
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
        if (m->req_data && (m->wr || m->req_send_in_read)) {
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
        } else if (m->req_stop) {
            m->req_stop = false;
            i2c_sched(m, 1);
            m->istate = I_STOPLO;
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
        m->istate = I_FRAME;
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
        if (!m->wr && m->istate == I_FRAME) {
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

static uint8_t port_read8(ExwordMachine *m, unsigned o)
{
    uint8_t latch = m->port[o];

    if (!((o >= 0x120 && o < 0x140) || (o >= 0x160 && o < 0x166))) {
        return 0;
    }
    switch (o) {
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
    /* mirror_address_window: panel is mounted rotated */
    if (m->sam_mx && m->hi_x <= LCD_W) {
        int lo = LCD_W - m->hi_x, hi = LCD_W - m->lo_x;
        m->lo_x = lo;
        m->hi_x = hi;
    }
    if (m->sam_my && m->lo_y >= LCD_YOFF && m->hi_y <= LCD_YOFF + LCD_H) {
        int end = LCD_YOFF + LCD_H;
        int lo = end - (m->hi_y - LCD_YOFF), hi = end - (m->lo_y - LCD_YOFF);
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
    if (m->pos_x >= 0 && m->pos_x < LCD_W && m->pos_y >= 0 &&
        m->pos_y < GRAM_H) {
        m->gram[m->pos_y * LCD_W + m->pos_x] = rgb565(v);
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
    .read = lcd_read, .write = lcd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* display console: panel shown rotated 180 degrees like clemu screenshots */
static void exword_gfx_update(void *opaque)
{
    ExwordMachine *m = opaque;
    DisplaySurface *ds = qemu_console_surface(m->con);
    uint32_t *dst = surface_data(ds);
    int x, y;

    if (!m->lcd_dirty && surface_width(ds) == LCD_W) {
        return;
    }
    if (surface_width(ds) != LCD_W || surface_height(ds) != LCD_H) {
        qemu_console_resize(m->con, LCD_W, LCD_H);
        ds = qemu_console_surface(m->con);
        dst = surface_data(ds);
    }
    for (y = 0; y < LCD_H; y++) {
        for (x = 0; x < LCD_W; x++) {
            dst[(LCD_H - 1 - y) * LCD_W + (LCD_W - 1 - x)] =
                m->gram[(y + LCD_YOFF) * LCD_W + x];
        }
    }
    m->lcd_dirty = false;
    dpy_gfx_update(m->con, 0, 0, LCD_W, LCD_H);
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

/* absolute pointer -> touch panel */
static void exword_input_event(DeviceState *dev, QemuConsole *src,
                               InputEvent *evt)
{
    ExwordMachine *m = g_m;
    InputMoveEvent *mv;
    InputBtnEvent *btn;

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        mv = evt->u.abs.data;
        if (mv->axis == INPUT_AXIS_X) {
            /* the console shows GRAM rotated 180 degrees: undo that */
            m->tx = LCD_W - 1 - mv->value * LCD_W / 0x8000;
        } else if (mv->axis == INPUT_AXIS_Y) {
            m->ty = LCD_H - 1 - mv->value * LCD_H / 0x8000;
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
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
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

static uint64_t fl_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned idx = off / 4;

    if (idx >= 0x28) {
        return 0;
    }
    if (size == 4 || idx == 0x2c / 4) {
        return m->fl[idx];   /* FLTRCR is an 8-bit register */
    }
    return (m->fl[idx] >> (8 * (3 - (off & 3)))) >> 0 & ((1u << (8 * size)) - 1);
}

static void fl_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned idx = off / 4;

    EXW_TRACE(LOG_UNIMP, "TRACE flctl w %x=%x pc=%x\n", (unsigned)off,
                  (unsigned)v, m->env->pc);
    if (idx >= 0x28) {
        return;
    }
    if (idx == 0x2c / 4) {
        /* FLTRCR: TRSTRT completes instantly, TREND is write-0-to-clear */
        uint32_t trend = (m->fl[idx] & 2) & (uint32_t)v;

        m->fl[idx] = (v & ~3u) | trend | ((v & 1) ? 2 : 0);
        if (v & 1) {
            /* no NAND attached: R/B# never goes ready -> busy timeout */
            m->fl[0x18 / 4] |= 0x1100;
        }
    } else if (size == 4) {
        m->fl[idx] = v & fl_mask(idx);
    } else {
        unsigned sh = 8 * (4 - (off & 3) - size);
        uint32_t mk = (size == 4 ? 0xffffffffu : ((1u << (8 * size)) - 1)) << sh;
        m->fl[idx] = ((m->fl[idx] & ~mk) | ((v << sh) & mk)) & fl_mask(idx);
    }
}

static const MemoryRegionOps fl_ops = {
    .read = fl_read, .write = fl_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Cmod2A character expansion, SDHI (no card)                          */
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

static void sd_reset(ExwordMachine *m)
{
    memset(m->sd, 0, sizeof(m->sd));
    m->sd[0x1c / 2] = 0;
    m->sd[0x1e / 2] = 0x80;
    m->sd[0x20 / 2] = 0xffff;
    m->sd[0x22 / 2] = 0xffff;
    m->sd[0x26 / 2] = 512;
    m->sd[0x28 / 2] = 0x40e0;
    m->sd[0xe0 / 2] = 1;
    m->sd[0xe2 / 2] = 0x490c;
}

static uint64_t sd_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;

    return m->sd[(off & 0xfe) / 2];
}

static void sd_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;
    unsigned i = (off & 0xfe) / 2;

    v &= 0xffff;
    if (off == 0x1c || off == 0x1e) {
        m->sd[i] = (m->sd[i] & v) | (off == 0x1e ? 0x80 : 0);
    } else if (off == 0) {
        m->sd[0] = v;
        /* no card: response timeout */
        memset(&m->sd[6], 0, 16);
        m->sd[0x1e / 2] &= ~0x7f;
        m->sd[0x1e / 2] |= 0x40;
        m->sd[0x1c / 2] |= 1;
    } else if (off == 0xe0 && !(v & 1)) {
        sd_reset(m);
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
    for (int ch = first; ch <= last; ch++) {
        float v = m->adc_vin[ch & 3];
        int code = (int)(v / 3.3f * 1024.0f + 0.5f);
        code = code < 0 ? 0 : code > 1023 ? 1023 : code;
        m->adc_addr[ch & 3] = code << 6;
    }
    m->adc_csr[(m->adc_ust & 0x8000) ? 1 : 0] |= ADC_ADF;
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

static void dma_run(ExwordMachine *m, int ch)
{
    AddressSpace *as = &address_space_memory;
    uint32_t chcr = m->dchcr[ch];
    int ts = ((chcr >> 20) & 3) << 2 | ((chcr >> 3) & 3);
    int sm = (chcr >> 12) & 3, dm = (chcr >> 14) & 3;
    int loops, sz;
    bool quad = false;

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
    ch = dma_chan(phys);
    if (ch >= 0 && size == 4) {
        switch (phys & 0xf) {
        case 0: m->dsar[ch] = v; break;
        case 4: m->ddar[ch] = v; break;
        case 8: m->dtcr[ch] = v; break;
        case 12:
            m->dchcr[ch] = v;
            dma_run(m, ch);
            break;
        }
    }
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read, .write = dma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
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
        m->key_flags |= 2;
        if (bits == 1) {
            m->key_flags |= 8;
        }
        key_update_irq(m);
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

static void rtc_arm(ExwordMachine *m)
{
    static const int div[8] = { 0, 128, 512, 2048, 8192, 16384, 32768, 65536 };
    int pes = (m->rcr2 >> 4) & 7;

    if (div[pes]) {
        timer_mod(m->rtc_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)div[pes] * 1000000000LL / 32768);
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
    int64_t us = m->rtc_base_us +
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000;
    GDateTime *t = g_date_time_new_from_unix_utc(us / 1000000);
    uint64_t r = 0;
    int y = g_date_time_get_year(t);

    switch (off) {
    case 0x00: r = (us % 1000000) * 128 / 1000000; break;
    case 0x02: r = bcd(g_date_time_get_second(t)); break;
    case 0x04: r = bcd(g_date_time_get_minute(t)); break;
    case 0x06: r = bcd(g_date_time_get_hour(t)); break;
    case 0x08: r = g_date_time_get_day_of_week(t) - 1; break;
    case 0x0a: r = bcd(g_date_time_get_day_of_month(t)); break;
    case 0x0c: r = bcd(g_date_time_get_month(t)); break;
    case 0x0e: r = ((y / 1000) << 12) | (((y / 100) % 10) << 8) |
                   (((y / 10) % 10) << 4) | (y % 10); break;
    case 0x10: r = m->rsecar; break;
    case 0x12: r = m->rminar; break;
    case 0x14: r = m->rhar; break;
    case 0x16: r = m->rwkar; break;
    case 0x18: r = m->rdayar; break;
    case 0x1a: r = m->rmonar; break;
    case 0x1c: r = m->rcr1; break;
    case 0x1e: r = m->rcr2; break;
    case 0x20: r = m->ryrar; break;
    case 0x24: r = m->rcr3; break;
    }
    g_date_time_unref(t);
    return r;
}

static void rtc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    switch (off) {
    case 0x10: m->rsecar = v; break;
    case 0x12: m->rminar = v; break;
    case 0x14: m->rhar = v; break;
    case 0x16: m->rwkar = v; break;
    case 0x18: m->rdayar = v; break;
    case 0x1a: m->rmonar = v; break;
    case 0x1c: m->rcr1 = v; break;
    case 0x1e:
        m->rcr2 = v;
        if (v & 0x80) {
            intr_raise(m, INTR_PRI);
        } else {
            intr_ack(m, INTR_PRI);
        }
        if (!timer_pending(m->rtc_timer)) {
            rtc_arm(m);
        }
        break;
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
/* BTU register block at 0xa4170000 (registers as used by the A5407CA  */
/* JBlend firmware; the unit itself is target/sh4/btu.c)               */
/* ------------------------------------------------------------------ */

#define BTU_SIGNATURE 0x000edcba

static uint64_t btu_read(void *opaque, hwaddr off, unsigned size)
{
    ExwordMachine *m = opaque;

    return off < 0x20 ? m->env->btu.ctl[off / 4] : 0;
}

static void btu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ExwordMachine *m = opaque;

    if (off < 0x20 && off != 0x1c) {
        if (off == 0x0c || off == 0x10 || off == 0x14) {
            v &= 0xffff;                            /* 16-bit config words */
        }
        m->env->btu.ctl[off / 4] = v;
    }
}

static const MemoryRegionOps btu_ops = {
    .read = btu_read, .write = btu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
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
    m->scfsr |= FS_TEND | FS_TDFE;          /* transmitter drains instantly */

    irq = ((m->scscr & SCR_RIE) && (m->scfsr & 0x93)) ||
          ((m->scscr & SCR_TIE) && (m->scfsr & FS_TDFE)) ||
          ((m->scscr & SCR_TEIE) && (m->scfsr & 0x90));
    if (irq != m->scif_irq) {
        m->scif_irq = irq;
        if (irq) {
            intr_raise(m, INTR_SCIF);
        } else {
            intr_ack(m, INTR_SCIF);
        }
    }
}

static int scif_can_read(void *opaque)
{
    ExwordMachine *m = opaque;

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
    case 0x1c: return m->scif_nrx;              /* TFDC always 0 */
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
        if (qemu_chr_fe_backend_connected(&m->scif_chr)) {
            qemu_chr_fe_write_all(&m->scif_chr, &c, 1);
        }
        break;
    }
    case 0x10:                                  /* write 0 to clear */
        m->scfsr &= v | 0xff0c;
        break;
    case 0x18:
        m->scfcr = v & 0x7ff;
        if (v & 2) {                            /* RFRST */
            m->scif_nrx = 0;
        }
        break;
    case 0x24: m->sclsr &= v; break;
    default: return;
    }
    scif_refresh(m);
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
    irq = (st & u->intenb0 & 0xfe00) != 0;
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

static void exword_reset(void *opaque)
{
    ExwordMachine *m = opaque;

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
    m->cs = CPU(cpu);
    m->gram = g_new0(uint32_t, LCD_W * GRAM_H);

    /* memory */
    memory_region_init_ram(&m->rom_mr, NULL, "exword.rom", 32 * MiB, &error_fatal);
    memory_region_add_subregion(sys, 0, &m->rom_mr);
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
    if (romfile) {
        gchar *d = NULL; gsize l = 0;
        if (g_file_get_contents(romfile, &d, &l, NULL)) {
            memcpy(memory_region_get_ram_ptr(&m->rom_mr), d,
                   MIN(l, 32 * MiB));
            g_free(d);
        } else {
            error_report("exword: cannot read ROM %s", romfile);
            exit(1);
        }
        g_free(romfile);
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
    add_io(m, &m->io_btu, &btu_ops, "exword.btu", 0x04170000, 0x20, 5);
    m->scfsr = FS_TEND | FS_TDFE;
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
    add_io(m, &m->io_flctl, &fl_ops, "exword.flctl", 0x04cc0000, 0x1100, 5);
    for (i = 0x20; i < 0x24; i++) {
        m->fl[i] = 0x03ff03ff;
    }
    add_io(m, &m->io_cmod, &cmod_ops, "exword.cmod2a", 0x04cd0000, 0x68, 5);
    add_io(m, &m->io_sdhi, &sd_ops, "exword.sdhi", 0x04cf0000, 0x100, 5);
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
    add_io(m, &m->io_dma, &dma_ops, "exword.dma", 0xfe008020, 0x13c, 5);
    add_io(m, &m->io_key, &key_ops, "exword.keysc", 0x044b0000, 0x20, 5);
    m->key_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, key_cb, m);
    timer_mod(m->key_timer, 20000000);
    add_io(m, &m->io_rtc, &rtc_ops, "exword.rtc", 0x0413fec0, 0x40, 5);
    m->rcr2 = 0x09;
    m->rtc_base_us = g_get_real_time();
    m->rtc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtc_cb, m);
    add_io(m, &m->io_ccn, &ccn_ops, "exword.ccn", 0x1f000000, 0x100, 5);
    memory_region_init_alias(&m->io_ccn_alias, NULL, "exword.ccn-alias",
                             &m->io_ccn, 0, 0x100);
    memory_region_add_subregion(sys, 0xff000000, &m->io_ccn_alias);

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
    m->tmu[2].running = true;
    m->tmu[2].last_ns = 0;
    tmu_resched(&m->tmu[2]);
    m->cmt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cmt_cb, m);
    m->i2c_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2c_cb, m);
    m->scl = m->sda = true;
    m->cmcsr = 0x0004;

    m->con = graphic_console_init(NULL, 0, &exword_gfx_ops, m);
    qemu_console_resize(m->con, LCD_W, LCD_H);
    qemu_input_handler_register(NULL, &exword_input);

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
    object_class_property_add_str(oc, "usbbridge", exword_get_usb, exword_set_usb);
    object_class_property_set_description(oc, "usbbridge",
        "Chardev id that carries the USB host bridge protocol");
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

static void exword_register_types(void)
{
    type_register_static(&exword_type);
}

type_init(exword_register_types)
