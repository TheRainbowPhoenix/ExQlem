/* norflash.c - see norflash.h */
#include "norflash.h"

#define UNLOCK1 0xAAAu          /* byte offsets of the x16 unlock addresses 0x555/0x2AA */
#define UNLOCK2 0x554u
#define ERASE_LIMIT   200000000u   /* poll iterations: a sector erase is well under a second */
#define PROGRAM_LIMIT 2000000u

static inline void w16(u32 off, u16 v) { *(volatile u16 *)(NOR_P2 + off) = v; }
static inline u16  r16(u32 off)        { return *(volatile u16 *)(NOR_P2 + off); }

static u32 irq_off(void)
{
    u32 sr, masked;
    __asm__ volatile ("stc sr, %0" : "=r"(sr));
    masked = sr | 0xF0u;
    __asm__ volatile ("ldc %0, sr" :: "r"(masked) : "memory");
    return sr;
}
static void irq_restore(u32 sr) { __asm__ volatile ("ldc %0, sr" :: "r"(sr) : "memory"); }

static void unlock(u32 sector)
{
    w16(sector + UNLOCK1, 0xAA);
    w16(sector + UNLOCK2, 0x55);
}

/* data polling: the chip returns status words until the operation ends */
static int poll(u32 off, u16 expect, u32 limit)
{
    while (r16(off) != expect) if (!limit--) return -1;
    return 0;
}

int nor_sector_erased(u32 off)
{
    u32 sector = off & ~(NOR_SECTOR - 1), i;
    const volatile u32 *p = (const volatile u32 *)(NOR_P2 + sector);
    for (i = 0; i < NOR_SECTOR / 4; i++) if (p[i] != 0xFFFFFFFFu) return 0;
    return 1;
}

int nor_range_erased(u32 off, u32 len)
{
    while (len) {
        if (!nor_sector_erased(off)) return 0;
        u32 step = NOR_SECTOR - (off & (NOR_SECTOR - 1));
        if (step >= len) break;
        off += step; len -= step;
    }
    return 1;
}

int nor_erase_sector(u32 off)
{
    u32 sector = off & ~(NOR_SECTOR - 1), sr;
    int r;
    if (sector >= NOR_SIZE) return -1;
    sr = irq_off();
    unlock(sector);
    w16(sector + UNLOCK1, 0x80);
    unlock(sector);
    w16(sector, 0x30);                              /* sector erase */
    r = poll(sector, 0xFFFF, ERASE_LIMIT);
    if (r == 0) r = poll(sector + NOR_SECTOR - 2, 0xFFFF, ERASE_LIMIT);
    w16(sector, 0xF0);                              /* back to read array */
    irq_restore(sr);
    if (r) return -1;
    return nor_sector_erased(sector) ? 0 : -1;
}

/* one write-buffer load: up to 32 words inside a 64-byte line of one sector */
static int program_line(u32 off, const u8 *src, u32 n)
{
    u32 sector = off & ~(NOR_SECTOR - 1), i, sr;
    u32 words = n / 2;
    u16 last = 0;
    int r;
    sr = irq_off();
    unlock(sector);
    w16(sector, 0x25);                              /* write to buffer */
    w16(sector, (u16)(words - 1));
    for (i = 0; i < words; i++) {
        last = ((u16)src[2 * i] << 8) | src[2 * i + 1];   /* the bytes as they lie in memory */
        w16(off + 2 * i, last);
    }
    w16(sector, 0x29);                              /* program buffer to flash */
    r = poll(off + 2 * (words - 1), last, PROGRAM_LIMIT);
    if (r) w16(sector, 0xF0);
    irq_restore(sr);
    if (r) return -1;
    for (i = 0; i < n; i++)
        if (*(const volatile u8 *)(NOR_P2 + off + i) != src[i]) return -1;
    return 0;
}

int nor_program(u32 off, const u8 *src, u32 len)
{
    if ((off | len) & 1u) return -1;
    if (off >= NOR_SIZE || len > NOR_SIZE - off) return -1;
    while (len) {
        u32 n = 64 - (off & 63);                    /* stay inside the 64-byte line */
        if (n > len) n = len;
        if (program_line(off, src, n)) return -1;
        off += n; src += n; len -= n;
    }
    return 0;
}
