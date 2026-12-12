#include "exw.h"
/* NAND test via FLCTL (nand=): ID, sector read, program (AND semantics), erase.
 * Command/descriptor values are the ones the stock ROM / UPDADN2 use. */
#define FL(o) (*(volatile u32 *)(0xa4cc0000u + (o)))
#define FLTRCR (*(volatile u8 *)(0xa4cc002cu))
static void clr(void) { FLTRCR = 0; FL(0x18) = 0xc0000; FL(0x18) = 0; }
static int go(void)
{
    FLTRCR = 1;
    return 0;
}
static int wait_end(void)
{
    for (int i = 0; i < 1000000; i++) { if (FLTRCR & 2) return 0; }
    return -1;
}
static void setadr(u32 s)   /* CY443 sector access is linear, not row/column */
{
    FL(0x0c) = s;
    FL(0x3c) = 0;
}
static void cmd1(u32 cdr, u32 dcr)
{
    clr(); FL(0) = 0x201; FL(8) = cdr; FL(4) = dcr; FL(0x0c) = 0; FL(0x3c) = 0; FL(0x14) = 4; go(); wait_end();
}
static int rd(u32 s, u32 n, u32 *m, u32 *sp)
{
    clr(); FL(0) = 0x00c40601; FL(8) = 0x3000; FL(4) = 0x82130000 | n; setadr(s); FL(0x14) = 0; FL(0x1c) = 0xffffff;
    go();
    u32 mw = 0, sw = 0;
    for (int i = 0; i < 1000000 && (mw < n * 128 || sw < n * 4); i++) {
        u32 c = FL(0x14);
        u32 am = (c >> 16) & 0xff, as = c >> 24;
        while (am-- && mw < n * 128) m[mw++] = FL(0x50);
        while (as-- && sw < n * 4) sp[sw++] = FL(0x60);
    }
    if (wait_end()) return -1;
    return (FL(0x18) & 0xf180) ? -2 : 0;
}
static int wr(u32 s, u32 n, u32 *m, u32 *sp)
{
    clr(); FL(0) = 0x00840601; FL(8) = 0x1080; FL(4) = 0x83330000 | n; setadr(s); FL(0x14) = 0; FL(0x1c) = 0xffffff;
    go();
    u32 mw = 0, sw = 0;
    for (int i = 0; i < 1000000 && (mw < n * 128 || sw < n * 4); i++) {
        u32 c = FL(0x14);
        u32 am = (c >> 16) & 0xff, as = c >> 24;
        while (am-- && mw < n * 128) FL(0x50) = m[mw++];
        while (as-- && sw < n * 4) FL(0x60) = sp[sw++];
    }
    if (wait_end()) return -1;
    return (FL(0x18) & 0xf180) ? -2 : 0;
}
static int erase(u32 s)
{
    clr(); FL(0) = 0x201; FL(8) = 0xd060; FL(4) = 0x051b0000; FL(0x0c) = s >> 3; FL(0x3c) = 0; FL(0x14) = 0; go();
    return wait_end();
}
/* CY443 uses channels 0 and 1 concurrently, with 16-byte requests
 * and distinct FIFOs. A count of 32 means 512 bytes, not 32 words. */
#define DM(o) (*(volatile u32 *)(0xfe008020u + (o)))
static int dma_pair(u32 sector, u32 count, u32 *m, u32 *sp, int write)
{
    clr();
    DM(0x0c) = 0; DM(0x1c) = 0;
    FL(0) = write ? 0x00840601 : 0x00c40601;
    FL(8) = write ? 0x1080 : 0x3000;
    FL(4) = (write ? 0x83330000 : 0x82130000) | count;
    setadr(sector); FL(0x14) = 0; FL(0x1c) = 0xffffff;
    DM(0x00) = write ? (u32)m & 0x1fffffff : 0xa4cc0050;
    DM(0x04) = write ? 0xa4cc0050 : (u32)m & 0x1fffffff;
    DM(0x08) = count * 32;
    DM(0x10) = write ? (u32)sp & 0x1fffffff : 0xa4cc0060;
    DM(0x14) = write ? 0xa4cc0060 : (u32)sp & 0x1fffffff;
    DM(0x18) = count;
    FL(0x18) = 0x330000;
    DM(0x0c) = write ? 0x201819 : 0x204819;
    DM(0x1c) = write ? 0x201819 : 0x204819;
    DM(0x40) = 1;
    go();
    for (int i = 0; i < 1000000; i++) {
        if ((DM(0x0c) & 2) && (DM(0x1c) & 2) && (FLTRCR & 2)) {
            return (DM(0x08) || DM(0x18) || (FL(0x18) & 0xf180)) ? -2 : 0;
        }
    }
    return -1;
}

static u32 mb[2 * 128], sb[2 * 4];
void _main(void)
{
    scif_init();
    puts_("NAND READY\n");
    cmd1(0xff, 0x00010000);
    check("reset done", FLTRCR & 2);
    cmd1(0x90, 0x01110000);
    check("read direct id", FL(0x10) == 0x9510daec);
    check("fifth id byte", (FL(0x20) >> 24) == 0x44);
    cmd1(0x90, 0x06110000);
    check("read fifo id", FL(0x24) == 0xecda1095 && (FL(0x24) >> 24) == 0x44);
    cmd1(0x70, 0x84110000);
    check("status ready", (FL(0x10) >> 24) & 0x40);
    check("read sector 5", rd(5, 1, mb, sb) == 0);
    check("main pattern", mb[0] == 0x05060708 && mb[127] == 0xa5a5a5a5 - 5);
    check("spare pattern", sb[0] == 0xdeadbe05 && sb[3] == 0x0badf00d);
    check("blank is ff", rd(300, 1, mb, sb) == 0 && mb[0] == 0xffffffff && sb[3] == 0xffffffff);
    for (int i = 0; i < 256; i++) mb[i] = 0x11000000 + i;
    for (int i = 0; i < 8; i++) sb[i] = 0x22000000 + i;
    check("program 2 sectors @256", wr(256, 2, mb, sb) == 0);
    u32 m2[256], s2[8];
    check("readback", rd(256, 2, m2, s2) == 0);
    int ok = 1;
    for (int i = 0; i < 256; i++) ok &= m2[i] == mb[i];
    for (int i = 0; i < 8; i++) ok &= s2[i] == sb[i];
    check("readback data", ok);
    for (int i = 0; i < 256; i++) mb[i] = 0x00ff00ff;
    for (int i = 0; i < 8; i++) sb[i] = 0xffffffff;
    check("reprogram ands", wr(256, 2, mb, sb) == 0 && rd(256, 1, m2, s2) == 0 && m2[0] == 0 && m2[1] == 1 && m2[2] == 0x00020002 % 0x10000 * 0 + (0x11000002 & 0x00ff00ff));
    check("erase block", erase(256) == 0);
    check("erased", rd(256, 2, m2, s2) == 0 && m2[0] == 0xffffffff && s2[7] == 0xffffffff);
    check("DMA read 2 sectors", dma_pair(5, 2, m2, s2, 0) == 0);
    check("DMA main/spare separate", m2[0] == 0x05060708 &&
          m2[127] == 0xa5a5a5a5 - 5 && s2[0] == 0xdeadbe05 &&
          s2[3] == 0x0badf00d && m2[128] == 0xffffffff &&
          s2[4] == 0xffffffff);
    for (int i = 0; i < 256; i++) mb[i] = 0x77000000 + i;
    for (int i = 0; i < 8; i++) sb[i] = 0x88000000 + i;
    check("DMA program 2 sectors", dma_pair(256, 2, mb, sb, 1) == 0);
    check("PIO read after DMA write", rd(256, 2, m2, s2) == 0);
    ok = 1;
    for (int i = 0; i < 256; i++) ok &= m2[i] == mb[i];
    for (int i = 0; i < 8; i++) ok &= s2[i] == sb[i];
    check("DMA program data correct", ok);
    check("erase DMA test block", erase(256) == 0);
    done("NAND");
}
