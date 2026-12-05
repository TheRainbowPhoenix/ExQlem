typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32;
#define PRDR  (*(volatile u8 *)0xa405013c)
#define PLDR  (*(volatile u8 *)0xa4050134)
#define LCD   (*(volatile u16 *)0xb4000000)
#define ICDR  (*(volatile u8 *)0xa4470000)
#define ICCR  (*(volatile u8 *)0xa4470004)
#define ICSR  (*(volatile u8 *)0xa4470008)
#define ICIC  (*(volatile u8 *)0xa447000c)
#define ICCL  (*(volatile u8 *)0xa4470010)
#define ICCH  (*(volatile u8 *)0xa4470014)
static void cmd(u8 c){ PRDR = 0x00; LCD = c; }
static void dat(u8 d){ PRDR = 0x10; LCD = d; }
static void px(u16 c){ PRDR = 0x10; LCD = c; }
static void win(int x0,int y0,int x1,int y1){
    y0+=40; y1+=40;
    cmd(0x2a); dat(x0>>8); dat(x0); dat(x1>>8); dat(x1);
    cmd(0x2b); dat(y0>>8); dat(y0); dat(y1>>8); dat(y1);
    cmd(0x2c);
}
static void fill(int x,int y,int w,int h,u16 c){ win(x,y,x+w-1,y+h-1); for(int i=0;i<w*h;i++) px(c); }
/* byte-wise polled I2C: write cmd to 0x90, read two bytes from 0x91 */
static int i2c_wait(u8 mask,int n){ while(n--){ if(ICSR & mask) return 1; } return 0; }
#define W(m,code) do { if(!i2c_wait(m,2000000)) return code; } while(0)
static int touch_read(u8 command, u16 *out){
    u8 hi, lo;
    ICCR = 0x80; ICCL = 0x29; ICCH = 0x22; ICIC = 0x01;   /* DTEE */
    ICCR = 0x94;                       /* start, transmit */
    W(1,-1);                           /* DTE */
    ICIC = 0x02;                       /* WAITE only */
    ICDR = 0x90;  W(2,-2);             /* address, wait for WAIT */
    ICDR = command; ICSR = 0;  W(2,-3);/* command byte */
    ICCR = 0x94; ICIC = 0x03; ICSR = 0; W(1,-4);       /* restart; DTE */
    ICIC = 0x02;
    ICDR = 0x91;  W(2,-5);             /* address (read) */
    ICCR = 0x81; ICSR = 0;             /* receive mode */
    W(2,-6);                           /* first byte clocked */
    ICIC = 0x03; ICSR = 0;  W(1,-7);   /* ack, DTE: byte ready */
    hi = ICDR;
    W(2,-8);                           /* second byte clocked */
    ICCR = 0xc0; ICSR = 0;  W(1,-9);   /* NACK last byte */
    lo = ICDR;
    ICIC = 0; ICSR = 0; ICCR = 0;
    *out = (hi<<8)|lo; return 0;
}
volatile u32 *dbg=(volatile u32*)0x8c020000;
void _main(void){
    cmd(0x36); dat(0x00);
    fill(0,0,528,320,0x0000);
    for(int i=0;i<8;i++) fill(i*66,0,66,100,(u16)((i&1?0xf800:0)|(i&2?0x07e0:0)|(i&4?0x001f:0)));
    fill(0,100,528,10,0xffff);
    fill(10,120,200,80,0xf800); fill(220,120,200,80,0x07e0); fill(430,120,90,80,0x001f);
    fill(0,0,4,4,0xffff); fill(524,316,4,4,0xffff);
    for(;;){
        if(!(PLDR & 1)){                  /* pen down */
            u16 x=0,y=0; int r1,r2;
            dbg[0]++; r1=touch_read(0xc4,&x); r2=touch_read(0xd4,&y); dbg[1]=r1; dbg[2]=r2; dbg[3]=x; dbg[4]=y;
            int px_ = ((x>>4)-0x7e)*256/0x689, py_=((y>>4)-0xe9)*256/0xb17;
            if(px_>2&&px_<525&&py_>2&&py_<317) fill(px_-2,py_-2,5,5,0xffe0);
        }
    }
}
