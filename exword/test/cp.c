#include "exw.h"
/* classpad machine test: LCD (R61523 @0x14000000, window x+40), RGB565 VRAM in RAM,
 * I2C touch chip @0x80 (reg 0x84 x/y/z, 0x68 status), pen on PRDR bit5, KEYSC matrix. */
#define PRDR  (*(volatile u8 *)0xa405013c)
#define LCD   (*(volatile u16 *)0xb4000000)
#define ICDR  (*(volatile u8 *)0xa4470000)
#define ICCR  (*(volatile u8 *)0xa4470004)
#define ICSR  (*(volatile u8 *)0xa4470008)
#define ICIC  (*(volatile u8 *)0xa447000c)
#define ICCL  (*(volatile u8 *)0xa4470010)
#define ICCH  (*(volatile u8 *)0xa4470014)
#define KIU0  (*(volatile u16 *)0xa44b0000)
#define W_ 320
#define H_ 528
static void cmd(u8 c) { PRDR = 0x00; LCD = c; }
static void dat(u8 d) { PRDR = 0x10; LCD = d; }
static void px(u16 c) { PRDR = 0x10; LCD = c; }
static void win(int x0, int y0, int x1, int y1)
{
    x0 += 40; x1 += 40;
    cmd(0x2a); dat(x0 >> 8); dat(x0); dat(x1 >> 8); dat(x1);
    cmd(0x2b); dat(y0 >> 8); dat(y0); dat(y1 >> 8); dat(y1);
    cmd(0x2c);
}
static void fill(int x, int y, int w, int h, u16 c)
{
    win(x, y, x + w - 1, y + h - 1);
    for (int i = 0; i < w * h; i++) px(c);
}
static int i2c_wait(u8 mask, int n) { while (n--) { if (ICSR & mask) return 1; } return 0; }
#define WT(m, code) do { if (!i2c_wait(m, 3000000)) return code; } while (0)
/* write reg to slave 0x80, restart, read n bytes from 0x81 */
static int tc_read(u8 reg, u8 *out, int n)
{
    ICCR = 0x80; ICCL = 0x29; ICCH = 0x22; ICIC = 0x01;
    ICCR = 0x94; WT(1, -1);
    ICIC = 0x02;
    ICDR = 0x80; WT(2, -2);
    ICDR = reg; ICSR = 0; WT(2, -3);
    ICCR = 0x94; ICIC = 0x03; ICSR = 0; WT(1, -4);
    ICIC = 0x02;
    ICDR = 0x81; WT(2, -5);
    ICCR = 0x81; ICSR = 0; WT(2, -6);
    for (int i = 0; i < n - 1; i++) {
        ICIC = 0x03; ICSR = 0; WT(1, -7);
        out[i] = ICDR;
        WT(2, -8);
    }
    ICCR = 0xc0; ICSR = 0; WT(1, -9);
    /* Match gint's final DTE ISR: mask DTE, read the final byte, then
     * poll BUSY with dummy ICDR accesses before disabling the controller. */
    ICIC &= ~1;
    out[n - 1] = ICDR;
    for (int i = 0; i < 3000000 && (ICSR & 0x10); i++) {
        ICDR = ICDR;
    }
    if (ICSR & 0x10) return -10;
    ICIC = 0; ICSR = 0; ICCR = 0;
    return 0;
}
void _main(void)
{
    volatile u16 *vram = (volatile u16 *)0xac100000; /* RGB565 big-endian, clear of the test code at 0x8c010000 */
    u8 b[16];
    int r, n;

    scif_init();
    /* LCD controller path: top half red, bottom half blue */
    cmd(0x36); dat(0x00);
    fill(0, 0, W_, H_ / 2, 0xf800);
    fill(0, H_ / 2, W_, H_ / 2, 0x001f);
    /* VRAM path (used with vram=0x0c100000): left green, right yellow */
    for (int y = 0; y < H_; y++)
        for (int x = 0; x < W_; x++)
            vram[y * W_ + x] = x < W_ / 2 ? 0x07e0 : 0xffe0;
    puts_("CP READY\n");
    /* pen: PRDR bit5 low = pressed */
    for (n = 0; n < 200000000 && (PRDR & 0x20); n++) { }
    check("pen down on PRDR bit5", !(PRDR & 0x20));
    r = tc_read(0x68, b, 2);
    check("touch status read ok", r == 0);
    check("touch status = 0x43 (pen down)", b[0] == 0x43);
    r = tc_read(0x84, b, 16);
    check("touch data read ok", r == 0);
    {
        int rx = ((b[0] << 8) | b[1]) >> 4, ry = ((b[2] << 8) | b[3]) >> 4;
        int z = (b[4] << 8) | b[5];
        int tx = (rx - 0x1b8) * 256 / 0x9e5, ty = (ry - 0x104) * 256 / 0x660;
        puts_("TOUCH "); puthex(tx); puts_(" "); puthex(ty); puts_("\n");
        check("touch x ~160", tx >= 159 && tx <= 161);
        check("touch y ~264", ty >= 263 && ty <= 265);
        check("touch z nonzero", z != 0);
    }
    r = tc_read(0x84, b, 16);
    check("touch repeated 16-byte transaction and STOP", r == 0);
    puts_("CP KEYWAIT\n");
    for (n = 0; n < 200000000 && !(KIU0 & 0x400); n++) { }
    check("EXE key (row1 col2) in KIU0", (KIU0 & 0x400) != 0);
    done("CP");
}
