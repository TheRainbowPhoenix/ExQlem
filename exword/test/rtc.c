#include "exw.h"
/* The calendar programming sequence and carry flag are from CY443.
 * Wait on the virtual RTC, not host wall time or instruction count. */
#define R8(o) (*(volatile u8 *)(0xa413fec0u + (o)))
#define R16(o) (*(volatile u16 *)(0xa413fec0u + (o)))
static void set_clock(u16 year, u8 mon, u8 day, u8 dow, u8 h, u8 m, u8 s)
{
    R8(0x1e) = (R8(0x1e) & 0xfe) | 2;
    R16(0x0e) = year;
    R8(0x0c) = mon; R8(0x0a) = day; R8(8) = dow;
    R8(6) = h; R8(4) = m; R8(2) = s;
}
void _main(void)
{
    scif_init();
    puts_("RTC READY\n");
    set_clock(0x2024, 2, 0x28, 3, 0x23, 0x59, 0x59);
    check("calendar writable while stopped", R16(0x0e) == 0x2024 &&
          R8(0x0c) == 2 && R8(0x0a) == 0x28 && R8(2) == 0x59);
    check("RESET self clears", !(R8(0x1e) & 2) && R8(0) == 0);
    R8(0x1c) = 0x10;
    R8(0x1e) = 9;
    /* No enabled CPU interrupts in this test: check the peripheral flags. */
    while (R8(2) == 0x59) {}
    check("leap day midnight rollover", R16(0x0e) == 0x2024 &&
          R8(0x0c) == 2 && R8(0x0a) == 0x29 &&
          R8(8) == 4 && R8(6) == 0 && R8(4) == 0);
    while (!(R8(0x1c) & 0x80)) {}
    check("carry flag", R8(0x1c) & 0x80);
    R8(0x1c) = 0;
    check("carry clear", !(R8(0x1c) & 0x80));
    R8(0x1e) = 8;
    u8 sec = R8(2), sub = R8(0);
    /* PRI keeps running from its own divider even with calendar stopped. */
    R8(0x1e) = 0x58;
    while (!(R8(0x1e) & 0x80)) {}
    check("calendar frozen", R8(2) == sec && R8(0) == sub);
    R8(0x1e) = 8;
    check("periodic flag clear", !(R8(0x1e) & 0x80));
    done("RTC");
}
