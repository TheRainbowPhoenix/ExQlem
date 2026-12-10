/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef EXQLEM_SPU_DMA_H
#define EXQLEM_SPU_DMA_H

#include "native_core.h"
#include <stdbool.h>
#include <stdint.h>

/* The bus returns physical 32-bit words in guest byte order. No worker
 * invokes these callbacks: service runs between stopped worker grants. */
typedef struct SpuDmaBus {
    void *opaque;
    bool (*read)(void *opaque, uint32_t address, uint32_t *value);
    bool (*write)(void *opaque, uint32_t address, uint32_t value);
} SpuDmaBus;

/* Service at most budget transfers per channel. Return transfers completed,
 * or -1 on unsupported configuration/bus fault. The failed word is not
 * acknowledged. Timing is provisional: one transfer per grant cycle. */
int spu_dma_service(Core *core, const SpuDmaBus *bus, unsigned budget);

#endif
