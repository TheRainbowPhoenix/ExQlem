#include "exw.h"
/* SDHI test: card init (CMD0/8/ACMD41/2/3/7), CSD, single and multi-block read/write via PIO */
#define SD ((volatile u16 *)0xa4cf0000)
#define R_CMD   (0x00/2)
#define R_ARG0  (0x04/2)
#define R_ARG1  (0x06/2)
#define R_STOP  (0x08/2)
#define R_SECCNT (0x0a/2)
#define R_RSP   (0x0c/2)
#define R_INFO1 (0x1c/2)
#define R_INFO2 (0x1e/2)
#define R_SIZE  (0x26/2)
#define R_BUF   (0x30/2)

static u32 rsp(int i) { return SD[R_RSP + 2 * i] | ((u32)SD[R_RSP + 2 * i + 1] << 16); }

static int cmd(u16 c, u32 arg)
{
    SD[R_INFO1] = (u16)~0x05; SD[R_INFO2] = (u16)~0x7f;
    SD[R_ARG0] = arg & 0xffff; SD[R_ARG1] = arg >> 16;
    SD[R_CMD] = c;
    for (int i = 0; i < 1000 && !(SD[R_INFO1] & 1); i++) { }
    return (SD[R_INFO2] & 0x7f) ? -1 : 0;
}

static void rd_block(u32 lba, u8 *out, int n)
{
    SD[R_SIZE] = 512; SD[R_SECCNT] = n;
    cmd(n > 1 ? 18 | 0x800 | 0x1000 | 0x2000 : 17 | 0x800 | 0x1000, lba);
    for (int b = 0; b < n; b++) {
        while (!(SD[R_INFO2] & 0x100)) { }
        SD[R_INFO2] = (u16)~0x100;
        for (int i = 0; i < 256; i++) { u16 w = SD[R_BUF]; *out++ = w >> 8; *out++ = w; }
    }
    while (!(SD[R_INFO1] & 4)) { }
    if (n > 1) cmd(12, 0);
}

static void wr_block(u32 lba, const u8 *in, int n)
{
    SD[R_SIZE] = 512; SD[R_SECCNT] = n;
    cmd(n > 1 ? 25 | 0x800 | 0x2000 : 24 | 0x800, lba);
    for (int b = 0; b < n; b++) {
        while (!(SD[R_INFO2] & 0x200)) { }
        SD[R_INFO2] = (u16)~0x200;
        for (int i = 0; i < 256; i++) { u16 w = ((u16)in[0] << 8) | in[1]; in += 2; SD[R_BUF] = w; }
    }
    while (!(SD[R_INFO1] & 4)) { }
    if (n > 1) cmd(12, 0);
}

static u8 buf[2048];

void _main(void)
{
    scif_init();
    puts_("SD READY\n");
    check("card present", (SD[R_INFO1] & 0x20) && (SD[R_INFO1] & 0x80));
    check("cmd0", cmd(0, 0) == 0);
    check("cmd8", cmd(8, 0x1aa) == 0 && (rsp(0) & 0xfff) == 0x1aa);
    u32 ocr = 0;
    for (int i = 0; i < 10; i++) { cmd(41 | 0x40, 0x40ff8000); ocr = rsp(0); if (ocr & 0x80000000) break; }
    check("acmd41 ready+ccs", (ocr & 0xc0000000) == 0xc0000000);
    check("cmd2", cmd(2, 0) == 0);
    check("cmd3", cmd(3, 0) == 0 && (rsp(0) >> 16) != 0);
    u32 rca = rsp(0) & 0xffff0000;
    check("cmd9 csd", cmd(9, rca) == 0);
    /* CSD v2 C_SIZE: raw word layout per TMIO: resp0..3 hold CSD>>8 */
    u32 w = rsp(1);
    u32 c_size = (((w >> 24) & 0x3f) << 16) | (((w >> 16) & 0xff) << 8) | ((w >> 8) & 0xff);   /* bits 69:48 */
    puts_("c_size="); puthex(c_size); puts_("\n");
    check("csd size 8MiB", c_size == 15);
    check("cmd7", cmd(7, rca) == 0);
    rd_block(0, buf, 1);
    check("lba0 mbr sig", buf[510] == 0x55 && buf[511] == 0xaa);
    rd_block(3, buf, 1);
    check("lba3 pattern", buf[0] == 3 && buf[1] == 3 && buf[511] == (3 ^ 0xff));
    rd_block(10, buf, 3);
    check("multi read", buf[0] == 10 && buf[512] == 11 && buf[1024] == 12 && buf[1535] == (12 ^ 0xff));
    for (int i = 0; i < 512; i++) buf[i] = i + 7;
    wr_block(20, buf, 1);
    for (int i = 0; i < 1024; i++) buf[i] = 0xa0 ^ i;
    wr_block(30, buf, 2);
    u8 b2[1024];
    rd_block(20, b2, 1);
    check("write/readback", b2[0] == 7 && b2[100] == (u8)107);
    rd_block(30, b2, 2);
    check("multi write/readback", b2[0] == 0xa0 && b2[1023] == (u8)(0xa0 ^ 1023));
    rd_block(0x7fffff, b2, 1);   /* beyond the image: no crash */
    check("oob read survives", 1);
    done("SD");
}
