#include "exw.h"
/* NOR test: CFI query, word program, sector erase on the persistent pflash (nor=) */
#define NOR(off) (*(volatile u16 *)(0xa0000000u + (off)))
static void unlock(void) { NOR(0xaaa) = 0xaa; NOR(0x554) = 0x55; }
static void reset(void) { NOR(0) = 0xf0; }
static int prog(u32 off, u16 v)
{
    unlock(); NOR(0xaaa) = 0xa0; NOR(off) = v;
    for (int i = 0; i < 100000; i++) { if (NOR(off) == v) return 0; }
    return -1;
}
static int erase(u32 off)
{
    unlock(); NOR(0xaaa) = 0x80; unlock(); NOR(off) = 0x30;
    for (int i = 0; i < 1000000; i++) { if (NOR(off) == 0xffff) return 0; }
    return -1;
}
void _main(void)
{
    scif_init();
    puts_("NOR READY\n");
    NOR(0xaa) = 0x98;
    check("cfi QRY", NOR(0x20) == 'Q' && NOR(0x22) == 'R' && NOR(0x24) == 'Y');
    reset();
    check("array data", NOR(0x1000) == 0x1234);
    u32 big = 0x1a20000;
    check("fls0 region erased", NOR(big) == 0xffff);
    check("program word", prog(big, 0xa55a) == 0);
    check("program readback", NOR(big) == 0xa55a);
    check("program clears only", (prog(big, 0x00ff), NOR(big) == 0x005a));
    check("erase sector", erase(big) == 0);
    check("erased reads ff", NOR(big) == 0xffff && NOR(big + 0x1fffe) == 0xffff);
    check("prog after erase", prog(big + 2, 0x1357) == 0);
    done("NOR");
}
