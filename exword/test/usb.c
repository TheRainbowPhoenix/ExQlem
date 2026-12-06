#include "exw.h"
/*
 * Bare-metal USB function: enumerates (device/config/string0 descriptors),
 * handles SET_ADDRESS/SET_CONFIGURATION, one vendor control pair
 * (0x40/0x10 store 8 bytes, 0xc0/0x11 read them back) and bulk echo:
 * data received on OUT ep 2 comes back upper-cased on IN ep 1.
 */
#define U16(o) (*(volatile u16 *)(0xa4d80000 + (o)))
#define U8(o)  (*(volatile u8  *)(0xa4d80000 + (o)))
#define SYSCFG 0x00
#define BUSWAIT 0x02
#define CFIFO 0x14
#define D0FIFO 0x18
#define D1FIFO 0x1c
#define CFIFOSEL 0x20
#define CFIFOCTR 0x22
#define D0FIFOSEL 0x28
#define D0FIFOCTR 0x2a
#define D1FIFOSEL 0x2c
#define D1FIFOCTR 0x2e
#define INTENB0 0x30
#define BRDYENB 0x36
#define BEMPENB 0x3a
#define INTSTS0 0x40
#define BRDYSTS 0x46
#define BEMPSTS 0x4a
#define USBADDR 0x50
#define USBREQ 0x54
#define USBVAL 0x56
#define USBINDX 0x58
#define USBLENG 0x5a
#define DCPMAXP 0x5e
#define DCPCTR 0x60
#define PIPESEL 0x64
#define PIPECFG 0x68
#define PIPEMAXP 0x6c
#define PIPECTR(p) (0x70 + 2 * ((p) - 1))

static const u8 dev_desc[18] = { 18, 1, 0x00, 0x02, 0, 0, 0, 64, 0xcf, 0x07, 0x02, 0x61, 0x77, 0x01, 0, 0, 0, 1 };
static const u8 cfg_desc[32] = {
    9, 2, 32, 0, 1, 1, 0, 0xc0, 50,
    9, 4, 0, 0, 2, 0xff, 0, 0, 0,
    7, 5, 0x02, 2, 64, 0, 0,          /* OUT ep 2 */
    7, 5, 0x81, 2, 64, 0, 0,          /* IN  ep 1 */
};
static const u8 str0[4] = { 4, 3, 0x09, 0x04 };
static u8 vendor[8];

static void dcp_write(const u8 *d, int n)
{
    U16(CFIFOSEL) = 0x0120;                 /* BIGEND | ISEL | CURPIPE=0 */
    while (!(U16(CFIFOCTR) & 0x2000)) { }
    for (int i = 0; i < n; i++) U8(CFIFO) = d[i];
    if (n < 64) U16(CFIFOCTR) = 0x8000;     /* BVAL: short packet */
    U16(DCPCTR) = 1;                        /* PID=BUF */
}

static void setup(void)
{
    u16 req = U16(USBREQ), val = U16(USBVAL), len = U16(USBLENG);
    u8 bm = req & 0xff, br = req >> 8;
    U16(INTSTS0) = (u16)~0x0008;            /* VALID=0 */
    puts_("SETUP bm="); puthex(bm); puts_(" br="); puthex(br); puts_("\n");

    if (bm == 0x80 && br == 6) {
        int t = val >> 8, n;
        const u8 *d = 0; int sz = 0;
        if (t == 1) { d = dev_desc; sz = 18; }
        else if (t == 2) { d = cfg_desc; sz = 32; }
        else if (t == 3 && (val & 0xff) == 0) { d = str0; sz = 4; }
        if (d) { n = len < sz ? len : sz; dcp_write(d, n); }
        else U16(DCPCTR) = 2;               /* STALL */
    } else if (bm == 0x00 && br == 9) {
        U16(DCPCTR) = 1;                    /* accept */
    } else if (bm == 0x40 && br == 0x10) {
        while (!(U16(BRDYSTS) & 1)) { }     /* data stage arrives on pipe 0 */
        U16(BRDYSTS) = (u16)~1;
        U16(CFIFOSEL) = 0x0100;             /* BIGEND, read, CURPIPE=0 */
        int n = U16(CFIFOCTR) & 0xfff;
        for (int i = 0; i < n && i < 8; i++) vendor[i] = U8(CFIFO);
        U16(DCPCTR) = 1;
    } else if (bm == 0xc0 && br == 0x11) {
        dcp_write(vendor, len < 8 ? len : 8);
    } else {
        U16(DCPCTR) = 2;
    }
    U16(DCPCTR) = U16(DCPCTR) | 4;          /* CCPL */
}

static void pipes_init(void)
{
    U16(PIPESEL) = 1; U16(PIPECFG) = 0x4000 | 0x0002; U16(PIPEMAXP) = 64;   /* bulk OUT ep 2 */
    U16(PIPESEL) = 2; U16(PIPECFG) = 0x4000 | 0x0010 | 0x0001; U16(PIPEMAXP) = 64; /* bulk IN ep 1 */
    U16(PIPESEL) = 0;
    U16(PIPECTR(1)) = 1; U16(PIPECTR(2)) = 1;
    U16(BRDYENB) = 0x0003;
}

void _main(void)
{
    int echoes = 0, configured = 0;
    scif_init();
    puts_("USB READY\n");
    U16(SYSCFG) = 0x0400;                   /* SCKE */
    U16(BUSWAIT) = 5;
    U16(DCPMAXP) = 64;
    U16(INTENB0) = 0x9d00;
    U16(SYSCFG) = 0x0400 | 0x0010 | 0x0001; /* + DPRPU | USBE: attach */

    for (;;) {
        u16 st = U16(INTSTS0);
        if (st & 0x1000) {                  /* DVST */
            U16(INTSTS0) = (u16)~0x1000;
            int dvsq = (st >> 4) & 7;
            puts_("DVST "); puthex(dvsq); puts_("\n");
            if (dvsq == 3 && !configured) { configured = 1; pipes_init(); }
        }
        if (st & 0x0800) {                  /* CTRT */
            U16(INTSTS0) = (u16)~0x0800;
            if (st & 0x0008) setup();
        }
        if (configured && (U16(BRDYSTS) & 2)) {
            u8 buf[64]; int n;
            U16(BRDYSTS) = (u16)~2;
            U16(D0FIFOSEL) = 0x0101;        /* BIGEND, CURPIPE=1 */
            n = U16(D0FIFOCTR) & 0xfff;
            for (int i = 0; i < n; i++) {
                u8 c = U8(D0FIFO);
                buf[i] = (c >= 'a' && c <= 'z') ? c - 32 : c;
            }
            U16(D1FIFOSEL) = 0x0102;        /* CURPIPE=2 */
            while (!(U16(D1FIFOCTR) & 0x2000)) { }
            for (int i = 0; i < n; i++) U8(D1FIFO) = buf[i];
            if (n & 63) U16(D1FIFOCTR) = 0x8000;   /* a full packet leaves by itself */
            if (++echoes == 3) { puts_("echoed 3 packets\n"); check("bulk echo done", 1); done("USB"); }
        }
    }
}
