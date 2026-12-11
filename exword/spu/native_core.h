/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef EXQLEM_NATIVE_SPU_CORE_H
#define EXQLEM_NATIVE_SPU_CORE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Each instance belongs to one worker. Do not access it from another thread
 * while spu_run is in progress. Effects are valid until the next run. */
typedef struct SpuCore Core;
typedef struct {
    int32_t op, reg, src, sp, ptr, upd, imm, acc;
} Move;
typedef struct {
    uint32_t word;
    Move m[2], opm[2];
} Insn;
typedef struct {
    uint32_t sp, addr, value, aux;
    uint64_t cycle;
} Effect;
enum SpuEffectSpace { SPU_X, SPU_Y, SPU_IO, SPU_BT_WRITE, SPU_BT_READ, SPU_FSI_TX, SPU_FSI_DAC };
enum SpuStat {
    SPU_CYCLES,
    SPU_EXECUTED,
    SPU_GRANTED,
    SPU_TRANSFERS,
    SPU_PC,
    SPU_STOP,
    SPU_ERROR,
    SPU_FAULT_WORD,
    SPU_FETCHES,
    SPU_X_READS,
    SPU_Y_READS,
    SPU_IO_READS,
    SPU_X_WRITES,
    SPU_Y_WRITES,
    SPU_IO_WRITES,
    SPU_IDLE,
    SPU_UNSERVED,
    SPU_CREDIT,
    SPU_LATENCY
};
Core *spu_new(void);
void spu_free(Core *d);
void spu_decode_move(unsigned m, Move out[2]);
void spu_decode(uint32_t w, Insn *out);
int spu_program(Core *d, const uint32_t *p, unsigned n);
void spu_word(Core *d, unsigned a, uint32_t w);
void spu_insn(Core *d, unsigned a, const Insn *i);
void spu_start_pc(Core *d, unsigned pc);
int spu_bus_latency(Core *d, unsigned cycles);
void spu_set(Core *d, unsigned sp, unsigned a, unsigned v);
void spu_load(Core *d, unsigned sp, const uint32_t *p, unsigned n);
uint32_t spu_get(Core *d, unsigned sp, unsigned a);
uint32_t spu_cell(Core *d, unsigned c);
void spu_setcell(Core *d, unsigned c, unsigned v);
/* BT_READ: stop at bus boundary, consume returned event, call read_done,
 * then resume unserved budget. BT_WRITE: value is data, aux is byte width. */
unsigned spu_run(Core *d, unsigned budget);
const Effect *spu_effects(Core *d);
void spu_read_done(Core *d, unsigned val, unsigned ctrl);
/* Experimental FSI TX FIFO. Per-core instance, two ports. A configured
 * port reports its actual queued word count in ST[16:8]. Each accepted
 * write emits SPU_FSI_TX (addr=port, value=raw 24-bit word). The consumer
 * cadence is supplied by the host in DSP cycles/word; no silicon claim.
 * Zero period means manual drain; zero capacity disables the model. */
int spu_fsi_map(Core *d, unsigned base);
int spu_fsi_config(Core *d, unsigned port, unsigned capacity, unsigned period);
/* Capacity and drain period are in words; ST occupancy is in frames. */
int spu_fsi_frame_words(Core *d, unsigned port, unsigned words);
unsigned spu_fsi_drain(Core *d, unsigned port, unsigned words);
uint64_t spu_fsi_stat(Core *d, unsigned port, unsigned stat);
/* stats: 0 queued, 1 accepted, 2 drained, 3 overflow, 4 underrun */
/* Clocked PCM mode: complete frames at rational hz/rate intervals.
 * SPU_FSI_DAC value=24-bit PCM, aux=channel | 0x100 for underrun silence.
 * Explicit enable permits FIFO prefill. IRQ route is experimental. */
int spu_fsi_clock(Core *d, unsigned port, unsigned hz, unsigned rate);
int spu_fsi_enable(Core *d, unsigned port, int enable);
int spu_irq_route(Core *d, unsigned bit, unsigned vector);
int spu_fsi_irq(Core *d, unsigned port, unsigned threshold, unsigned bit, unsigned vector);
/* ROM-style FSI INT_ST/IEMSK/IMSK routing, separate from mailbox events. */
int spu_fsi_register_irq(Core *d, unsigned port, unsigned threshold, unsigned vector);
uint64_t spu_irq_entries(Core *d);
uint64_t spu_opcode_count(Core *d, unsigned major);
void spu_trace_opcodes(Core *d, int enabled);
/* Experimental external IRQ entry at an IDLE boundary. Caller supplies
 * vector 1..7; the interrupt controller/masks are not inferred here.
 * Returns 1 on entry, 0 if masked/not IDLE, -1 if unsafe state/vector. */
int spu_irq_wake(Core *d, unsigned vector);
uint64_t spu_stat(Core *d, unsigned k);
/* Debug: number of upcoming IO reads (>= 0xff40) to print on stderr. */
extern int spu_io_trace;
#ifdef __cplusplus
}
#endif
#endif
