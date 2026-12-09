/* tiny bare-metal helpers for the exword machine (SH7305, big endian) */
#ifndef EXW_H
#define EXW_H
#include <stdint.h>
/* Use the same exact types as nkshim/util.h and the BTU driver. */
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;

#define SCSMR  (*(volatile u16 *)0xa4410000)
#define SCBRR  (*(volatile u8  *)0xa4410004)
#define SCSCR  (*(volatile u16 *)0xa4410008)
#define SCFTDR (*(volatile u8  *)0xa441000c)
#define SCFSR  (*(volatile u16 *)0xa4410010)
#define SCFRDR (*(volatile u8  *)0xa4410014)
#define SCFCR  (*(volatile u16 *)0xa4410018)
#define SCFDR  (*(volatile u16 *)0xa441001c)

static inline void scif_init(void)
{
    SCSCR = 0;
    SCSMR = 0;
    SCBRR = 17;
    SCFCR = 0x06;            /* reset both FIFOs */
    SCFCR = 0x00;
    SCSCR = 0x30;            /* TE | RE */
}

static inline void putc_(char c)
{
    while (!(SCFSR & 0x20)) { }
    SCFTDR = c;
    SCFSR = (u16)~0x60;      /* clear TEND/TDFE */
}

static inline void puts_(const char *s) { while (*s) { if (*s == '\n') putc_('\r'); putc_(*s++); } }

static inline void puthex(u32 v)
{
    puts_("0x");
    for (int i = 28; i >= 0; i -= 4) putc_("0123456789abcdef"[(v >> i) & 15]);
}

static inline int getc_ready(void) { return SCFDR & 0x1f; }
static inline int getc_(void)
{
    while (!(SCFSR & 0x03)) { }
    u8 c = SCFRDR;
    SCFSR = (u16)~0x03;
    return c;
}

static int npass, nfail;
static inline void check(const char *name, int ok)
{
    puts_(ok ? "PASS " : "FAIL "); puts_(name); puts_("\n");
    if (ok) npass++; else nfail++;
}
static inline void done(const char *tag)
{
    puts_(tag); puts_(" DONE pass="); puthex(npass); puts_(" fail="); puthex(nfail); puts_("\n");
    for (;;) { }
}
#endif
