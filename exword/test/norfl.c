#include "exw.h"
#include "nkshim/norflash.h"
/* wince-classpad's real NOR flasher (dbt/hhk/norflash.c, unmodified): erase + write-buffer program on the 64 MiB part */
static u8 data[300];
void _main(void)
{
    scif_init();
    puts_("NORFL READY\n");
    for (int i = 0; i < 300; i++) data[i] = i * 7 + 1;
    u32 off = 0x1A20000;
    check("sector initially erased", nor_sector_erased(off) == 1);
    check("erase", nor_erase_sector(off) == 0);
    check("program 300 bytes (write buffer)", nor_program(off + 2, data, 300 - 0) == 0);
    int ok = 1;
    for (int i = 0; i < 300; i++) if (*(volatile u8 *)(0xa0000000u + off + 2 + i) != data[i]) ok = 0;
    check("readback", ok);
    check("range not erased", !nor_range_erased(off, 0x20000));
    check("erase again", nor_erase_sector(off) == 0 && nor_range_erased(off, 0x20000));
    done("NORFL");
}
