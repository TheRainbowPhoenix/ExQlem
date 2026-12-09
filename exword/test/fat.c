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

__attribute__((unused)) static void wr_block(u32 lba, const u8 *in, int n)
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

static u8 sec[512];
static u16 rd16(const u8 *p) { return p[0] | (p[1] << 8); }
static u32 rd32(const u8 *p) { return rd16(p) | ((u32)rd16(p + 2) << 16); }

static int find(const char *name11, u32 *first, u32 *size, u32 root, u32 nroot)
{
    for (u32 s = 0; s < nroot * 32 / 512; s++) {
        rd_block(root + s, sec, 1);
        for (int i = 0; i < 512; i += 32) {
            if (sec[i] == 0) return -1;
            if (sec[i] == 0xe5 || (sec[i + 11] & 0x0f) == 0x0f) continue;
            int ok = 1;
            for (int k = 0; k < 11; k++) if (sec[i + k] != (u8)name11[k]) ok = 0;
            if (ok) { *first = rd16(sec + i + 26); *size = rd32(sec + i + 28); return 0; }
        }
    }
    return -1;
}

void _main(void)
{
    scif_init();
    puts_("FAT READY\n");
    cmd(0, 0); cmd(8, 0x1aa);
    for (int i = 0; i < 10; i++) { cmd(41 | 0x40, 0x40ff8000); if (rsp(0) & 0x80000000) break; }
    cmd(2, 0); cmd(3, 0);
    u32 rca = rsp(0) & 0xffff0000;
    cmd(7, rca);
    rd_block(0, sec, 1);
    check("boot sector sig", sec[510] == 0x55 && sec[511] == 0xaa);
    u32 bps = rd16(sec + 11), spc = sec[13], rsvd = rd16(sec + 14), nfat = sec[16];
    u32 nroot = rd16(sec + 17), fatsz = rd16(sec + 22);
    check("fat16 bpb", bps == 512 && spc && fatsz && (sec[54] == 'F' && sec[55] == 'A' && sec[56] == 'T'));
    u32 fat = rsvd, root = rsvd + nfat * fatsz, data = root + nroot * 32 / 512;
    u32 first, size;
    check("find T.TXT", find("T       TXT", &first, &size, root, nroot) == 0 && size == 6);
    rd_block(data + (first - 2) * spc, sec, 1);
    check("T.TXT content", sec[0] == 'h' && sec[4] == 'o' && sec[5] == '\n');
    check("find UPDADN3.BIN", find("UPDADN3 BIN", &first, &size, root, nroot) == 0);
    u32 sum = 0, n = 0, c = first;
    static u8 fb[512];
    while (c >= 2 && c < 0xfff0 && n < size) {
        for (u32 s = 0; s < spc && n < size; s++) {
            rd_block(data + (c - 2) * spc + s, sec, 1);
            for (int i = 0; i < 512 && n < size; i++, n++) sum = ((sum << 5) | (sum >> 27)) ^ sec[i];
        }
        rd_block(fat + (c * 2) / 512, fb, 1);
        c = rd16(fb + (c * 2) % 512);
    }
    puts_("size="); puthex(size); puts_(" sum="); puthex(sum); puts_("\n");
    check("whole file read", n == size);
    done("FAT");
}
