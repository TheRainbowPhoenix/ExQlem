/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "spu_dma.h"

#define DMAOR 0xff4d
#define IEVENTC 0xff48
#define IEMASKC 0xff46
#define IEMASKD 0xff49
#define IESETD 0xff4b
#define DMA_ENABLE 1u
#define DMA_COMPLETE 0x10u
#define SOURCE_FIXED 0x100000u
#define DEST_FIXED 0x200000u
#define BYTE_SWAP 0x400000u
#define HALF_SWAP 0x800000u
#define CIRCULAR 0x200u
#define CIRCULAR_DEST 0x100u
#define ADDRESS_MASK 0x7ffffcu

static bool spu_window(uint32_t address)
{
    return (address & 0xffc00000u) == 0xfe000000u;
}

static bool dsp_data(uint32_t address)
{
    unsigned offset = address & 0xfffffu;
    return spu_window(address) && (offset >= 0x40000 && offset < 0x8c000);
}

static uint32_t swap_external_word(uint32_t word, uint32_t control)
{
    if (control & BYTE_SWAP)
        word = __builtin_bswap32(word);
    if (control & HALF_SWAP)
        word = (word << 16) | (word >> 16);
    return word;
}

static uint32_t increment_address(Core *core, unsigned channel, uint32_t offset,
                                  uint32_t control, bool destination)
{
    unsigned fixed = destination ? DEST_FIXED : SOURCE_FIXED;
    if (control & fixed)
        return offset;
    uint32_t next = (offset + 4) & ADDRESS_MASK;
    if ((control & CIRCULAR) && !!(control & CIRCULAR_DEST) == destination) {
        unsigned loop = 0xffa0 + 4 * channel;
        if ((next & 0xffff) == (spu_get(core, SPU_IO, loop + 1) & 0xffff))
            next = (next & 0x7f0000) | (spu_get(core, SPU_IO, loop) & 0xfffc);
    }
    return next;
}

static int transfer(Core *core, const SpuDmaBus *bus, unsigned channel)
{
    unsigned reg = 0xff80 + 8 * channel;
    uint32_t control = spu_get(core, SPU_IO, reg + 6);
    uint32_t count = spu_get(core, SPU_IO, reg + 4) & 0xffff;
    if (!(control & DMA_ENABLE) || (control & DMA_COMPLETE))
        return 0;
    if (!count)
        return -1;

    /* The older CPU73050 implementation has broken mode-table shifts.
     * Only the following straightforward formats are modeled provisionally.
     * Inter-DSP GCOM and packed 24-bit streams are intentionally rejected. */
    unsigned mode = (control >> 12) & 7;
    if ((control & 0x30000) || mode == 7 || mode == 5)
        return -1;
    uint32_t src_offset = spu_get(core, SPU_IO, reg + 1) & ADDRESS_MASK;
    uint32_t dst_offset = spu_get(core, SPU_IO, reg + 3) & ADDRESS_MASK;
    uint32_t src = ((spu_get(core, SPU_IO, reg) & 0xff8000) << 8) | src_offset;
    uint32_t dst = ((spu_get(core, SPU_IO, reg + 2) & 0xff8000) << 8) | dst_offset;
    uint32_t value;
    if (!bus->read(bus->opaque, src, &value))
        return -1;
    if (!spu_window(src))
        value = swap_external_word(value, control);
    else if (dsp_data(src)) {
        if (mode == 1 || mode == 3)
            value >>= 8;
        else if (mode == 6)
            value &= 0xffff0000u;
    }
    if (!spu_window(dst))
        value = swap_external_word(value, control);
    else if (dsp_data(dst)) {
        if (mode == 1)
            value <<= 8;
        else if (mode == 3)
            value = (value << 8) & 0x00ffff00u;
        else if (mode == 2 || mode == 6)
            value &= 0xffff0000u;
    }
    if (!bus->write(bus->opaque, dst, value))
        return -1;
    spu_set(core, SPU_IO, reg + 1, increment_address(core, channel, src_offset, control, false));
    spu_set(core, SPU_IO, reg + 3, increment_address(core, channel, dst_offset, control, true));
    spu_set(core, SPU_IO, reg + 4, --count);
    if (!count) {
        uint32_t event = 1u << (channel * 4);
        spu_set(core, SPU_IO, reg + 6, control | DMA_COMPLETE);
        if (!(spu_get(core, SPU_IO, IEMASKC) & event))
            spu_set(core, SPU_IO, IEVENTC, spu_get(core, SPU_IO, IEVENTC) | event);
        if (!(spu_get(core, SPU_IO, IEMASKD) & event))
            spu_set(core, SPU_IO, IESETD, event);
    }
    return 1;
}

int spu_dma_service(Core *core, const SpuDmaBus *bus, unsigned budget)
{
    if (!core || !bus || !bus->read || !bus->write)
        return -1;
    if (!(spu_get(core, SPU_IO, DMAOR) & DMA_ENABLE))
        return 0;
    int total = 0;
    for (unsigned channel = 0; channel < 3; channel++) {
        for (unsigned i = 0; i < budget; i++) {
            int result = transfer(core, bus, channel);
            if (result < 0)
                return -1;
            if (!result)
                break;
            total += result;
        }
    }
    return total;
}
