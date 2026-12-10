/* SPDX-License-Identifier: GPL-2.0-or-later
 * ClassPad SPU2 execution core. Fixed cells, RAM and queued effects; no Python
 * calls or global mutable state. Derived from the supplied ClassPad ISA model,
 * not the unrelated PS2 SPU2-X audio ISA. Unsupported encodings fail closed.
 */
#include "native_core.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#define M24 0xffffffu
#define M48 UINT64_C(0xffffffffffff)
#define M56 UINT64_C(0xffffffffffffff)
#define MAXE 32768
#define NP 0xa000
#define NX 0xe000
#define NY 0x4000
/* move micro-ops: two independent halves or one single operation */
enum { NOP, LD, ST, MOV, IMM, LONG_LD, LONG_ST, LEA, CLR, ACCMOV, ACCIMM, XP_LD, UPDATE };
enum { X,Y,IO,BT_WRITE,BT_READ };
typedef struct { uint64_t mask; uint32_t v[64]; } Writes;
typedef struct { int t,rst,steal,sub; int64_t p; } Product;
typedef struct { unsigned n; Product p[2]; } Products;
typedef struct { int kind,t,x,y,op,half; } Term;
typedef struct { int end,count,start,succ,saved,role,live; int64_t push,arm; } Loop;
typedef struct { int64_t due; unsigned target; } Branch;
struct SpuCore {
    uint32_t c[64],x[NX],y[NY],io[65536]; Insn prog[NP];
    unsigned pc,steps; int64_t cursor,squash,slot,last_cycle,last_due; unsigned last_word;
    Loop loops[4],issued[4]; int nl,ni; Branch br[4]; int nb;
    Products prod; uint32_t xlatch,uf_addr,uf_val,uf_step; int uf_valid;
    int stopped,error; unsigned fault_word,fault_pc;
    unsigned pending,width,addr,val,ctrl,latency,transfers,offset,credit;
    int64_t bus_due;
    uint64_t unserved;
    unsigned ne; Effect e[MAXE];
    uint64_t executed,cycles,granted,reads[3],writes[3];
    unsigned idle;
};
static unsigned canon(unsigned c){return c<4?56+c:c;}
static uint32_t rd(const Core*d,unsigned c){return c<64?d->c[canon(c)]:0;}
static int64_t sx(uint64_t x,unsigned n){uint64_t m=UINT64_C(1)<<(n-1);return (int64_t)((x&(2*m-1))^m)-(int64_t)m;}
static uint32_t norm(unsigned c,uint32_t v){unsigned b=c/8,r=c%8,n=24,sign=0;switch(b){case 0:sign=1;break;case 1:n=16;break;case 2:n=16;sign=1;break;case 3:n=16;sign=r>=4;break;case 4:n=15;break;case 5:n=r>=4?16:15;break;case 6:n=r>=4?24:16;break;case 7:n=r>=4?8:24;sign=1;break;}return (sign?(uint32_t)sx(v,n):v&((1u<<n)-1))&M24;}
static void set(Writes*w,unsigned c,uint32_t v){c=canon(c);if(c>=44&&c<48){for(c=44;c<48;c++){w->mask|=UINT64_C(1)<<c;w->v[c]=v&65535;}return;}w->mask|=UINT64_C(1)<<c;w->v[c]=norm(c,v);}
static void load(Writes*w,unsigned c,uint32_t v,int acc){if(acc&&(c<4||(c>=56&&c<60))){unsigned k=c&3;set(w,56+k,v);set(w,52+k,0);set(w,60+k,v&0x800000?M24:0);}else set(w,c,v);}
static int64_t aval(const Core*d,unsigned k){if(k<4)return sx(((uint64_t)(rd(d,60+k)&255)<<48)|((uint64_t)rd(d,56+k)<<24)|rd(d,52+k),56);return sx(rd(d,k),24)*INT64_C(16777216);}
static void result(Writes*w,unsigned k,__int128 val){uint64_t v=(uint64_t)val;if(k<4){set(w,52+k,v);set(w,56+k,v>>24);set(w,60+k,v>>48);}else set(w,k,v>>24);}
static uint32_t port(const Core*d,unsigned c){if(c>=4)return rd(d,c);int64_t x=aval(d,c),h=x>>24;uint32_t l=x&M24,f=rd(d,50);int up=0;switch(f&3){case 1:up=l>=0x800000;break;case 2:up=h<0&&l;break;case 3:up=l>0x800000||(l==0x800000&&h>=0);break;}h=sx(h+up,32);if(f&0x800){if(h>0x7fffff)h=0x7fffff;if(h< -0x800000)h=-0x800000;}return h&M24;}
static uint64_t lng(const Core*d,unsigned k){uint32_t hi=rd(d,56+k),lo=rd(d,52+k),ext=rd(d,60+k)&255;if((rd(d,50)&0x800)&&ext!=(hi&0x800000?255:0))return ext&128?UINT64_C(0x800000000000):UINT64_C(0x7fffffffffff);return ((uint64_t)hi<<24)|lo;}
static void loadlong(Writes*w,unsigned k,uint64_t v){set(w,56+k,v>>24);set(w,52+k,v);set(w,60+k,(v>>47)&1?M24:0);}
static void commit(Core*d,const Writes*a,const Writes*b){uint64_t m=a->mask|b->mask;while(m){unsigned c=__builtin_ctzll(m);uint64_t bit=UINT64_C(1)<<c;m&=m-1;uint32_t v=(b->mask&bit)?b->v[c]:a->v[c];if(c!=50&&(a->mask&b->mask&bit))v=norm(c,v|a->v[c]);d->c[c]=v;}}
static void fail(Core*d,int e){d->error=e;d->stopped=3;d->fault_pc=d->pc;d->fault_word=d->pc<NP?d->prog[d->pc].word:0;}
static void effect(Core*d,unsigned sp,unsigned a,unsigned v,unsigned aux){if(d->ne==MAXE){fail(d,1);return;}d->e[d->ne++]=(Effect){sp,a,v,aux,(uint64_t)(d->cursor+d->offset)};}
static uint32_t mem(Core*d,unsigned sp,unsigned a){a&=65535;d->reads[sp]++;if(sp==IO)return d->io[a];if(sp==Y)return d->y[a<NY?a:NY-1];if(a>=NX)return d->uf_valid&&d->uf_addr==a&&d->steps-d->uf_step<=1?d->uf_val:d->xlatch;return d->xlatch=d->x[a];}
static void store(Core*d,unsigned sp,unsigned a,uint32_t v){a&=65535;v&=M24;d->writes[sp]++;if(sp==X){if(a>=NX){d->uf_valid=1;d->uf_addr=a;d->uf_val=v;d->uf_step=d->steps;return;}d->x[a]=v;}else if(sp==Y){if(a>=NY)return;d->y[a]=v;}else{d->io[a]=v;if(a==0xff5c&&(v&0x11)){unsigned sz=(v>>12)&3,dir=v&0x11,addr=((d->io[0xff56]&65535)<<16)|(d->io[0xff57]&65535);unsigned width=sz<3?4>>sz:0;if(d->pending||!width||(dir!=1&&dir!=16)||addr%width||addr<0x0c000000||addr>0x0d000000-width){fail(d,2);return;}d->pending=dir;d->width=width;d->addr=addr;d->val=((d->io[0xff58]&65535)<<16)|(d->io[0xff59]&65535);d->ctrl=v;d->bus_due=d->cursor+d->offset+d->latency;}}effect(d,sp,a,v,0);}
static unsigned rev16(unsigned v){unsigned r=0;for(int i=0;i<16;i++){r=(r<<1)|(v&1);v>>=1;}return r;}
static unsigned upd(const Core*d,unsigned ptr,int mode){unsigned p=rd(d,ptr)&65535;if(mode>=-2&&mode<=2)return (p+mode)&65535;unsigned off=rd(d,ptr+((ptr<16)?8:4))&65535;if(mode==3)return (p+off)&65535;if(mode==4)return (p-off)&65535;unsigned mr=rd(d,ptr+(ptr<16?24:16));if(!(mr&0x4000))return rev16(rev16(p)+rev16(off));int s=(int)sx(off,16),r=(int)p+s,m=mr&0x3fff;if(m){unsigned mask=0;while(mask<(unsigned)(m-1))mask=(mask<<1)|1;int base=p&~mask;if(s>=0){if(((r-((base+m)&65535))&0x1ffff)<0x10000)r-=m;}else if(r<base)r+=m;}return r&65535;}
/* Moves read the pre-word cells. For dual halves, both reads precede
 * either write, with the silicon register-pair collision rule. */
static void move(Core*d,const Move*m,Writes*w){uint32_t values[2]={0};int dest[2]={-1,-1};unsigned addr[2]={0},nv[2]={0};int update[2]={0};for(int j=0;j<2;j++){const Move*t=&m[j];if(t->op==NOP)continue;if(t->ptr>=0){addr[j]=(rd(d,t->ptr)+t->imm)&65535;update[j]=t->upd!=99;if(update[j])nv[j]=upd(d,t->ptr,t->upd);}switch(t->op){case LD:case XP_LD:values[j]=mem(d,t->sp,addr[j]);dest[j]=t->reg;if(t->op==XP_LD&&t->reg==t->ptr){if(t->upd)values[j]|=nv[j];update[j]=0;}break;case MOV:dest[j]=t->reg;values[j]=port(d,t->src);break;case IMM:dest[j]=t->reg;values[j]=t->imm;break;case ST:values[j]=port(d,t->reg);break;case LONG_LD:{uint64_t hi=mem(d,Y,addr[j]);loadlong(w,t->reg,(hi<<24)|mem(d,X,addr[j]));break;}case LONG_ST:{uint64_t v=lng(d,t->reg);store(d,Y,addr[j],v>>24);store(d,X,addr[j],v);break;}case LEA:set(w,t->reg,(rd(d,t->src)+t->imm+(t->sp>=0?rd(d,t->sp):0))&65535);break;case CLR:case UPDATE:break;case ACCMOV:loadlong(w,t->reg,lng(d,t->src));break;case ACCIMM:loadlong(w,t->reg,(uint64_t)(int64_t)t->imm);break;default:fail(d,3);return;}}
if(dest[0]>=0&&dest[1]>=0&&(dest[0]>>1)==(dest[1]>>1)){unsigned c=dest[0]|dest[1];load(w,c,values[(c&2)?0:1],1);}else for(int j=0;j<2;j++)if(dest[j]>=0)load(w,dest[j],values[j],m[j].acc);
for(int j=0;j<2;j++){if(m[j].op==ST||m[j].op==CLR)store(d,m[j].sp,addr[j],values[j]);if(update[j])set(w,m[j].ptr,nv[j]);}}
static int cond(unsigned f,unsigned c){int z=(f>>5)&1,n=(f>>4)&1,v=(f>>6)&1,lt=n^v;int r[]={0,1,z,!z,lt,!lt,z|lt,!z&&!lt};return r[c&7];}
static unsigned flags_s(int64_t x,int64_t y){int64_t t=x-y,r=sx(t,56);return ((x&M56)>=(y&M56))|((r<0)<<1)|((r==0)<<2)|((t!=r)<<3);}
static unsigned flags_u(int64_t x,int64_t y){uint64_t a=x&M48,b=y&M48;return (a>=b)|((a<b)<<1)|((a==b)<<2);}
static int alu(Core*d,uint32_t w,Writes*o){unsigned op=w>>24,k=(w>>21)&7,s=(w>>18)&7,b=(w>>15)&7;int64_t x=aval(d,s),y=aval(d,b),i=sx(b,3),h=i*INT64_C(16777216);unsigned cnt=rd(d,b)&63,f=rd(d,50);__int128 r=0;int wrap48=0;switch(op){case 0x80:case 0x81:r=x+i;wrap48=op==0x81;break;case 0x82:case 0x83:case 0x92:case 0x93:case 0xa2:case 0xa3:y=op<0x90?i:op<0xa0?h:y;set(o,50,(f&~0x7f8u)|((op&1?flags_u(x,y):flags_s(x,y))<<3));return 0;case 0x84:case 0x85:case 0x86:case 0x87:case 0x8c:case 0x8d:case 0x8e:case 0x8f:r=i;break;case 0x8b:r=sx(w>>15,6);break;case 0x9b:r=sx(w>>15,6)*INT64_C(16777216);break;case 0x9c:case 0x9d:case 0x9e:case 0x9f:r=h;break;case 0x88:r=x&i;break;case 0x89:r=x|i;break;case 0x8a:r=x^i;break;case 0x90:case 0x91:r=x+h;wrap48=op==0x91;break;case 0x94:case 0x95:r=(__int128)x*((__int128)1<<b);wrap48=op==0x95;break;case 0x96:r=x>>b;break;case 0x97:r=(x&M48)>>b;wrap48=1;break;case 0x98:r=x&h;break;case 0x99:r=x|h;break;case 0x9a:r=x^h;break;case 0xa0:case 0xa1:r=x+y;wrap48=op==0xa1;break;case 0xa4:case 0xa5:r=(__int128)x*((__int128)1<<cnt);wrap48=op==0xa5;break;case 0xa6:r=x>>cnt;break;case 0xa7:r=(x&M48)>>cnt;wrap48=1;break;case 0xa8:case 0xac:r=x&y;break;case 0xa9:case 0xad:r=x|y;break;case 0xaa:r=x^y;break;case 0xab:case 0xb6:case 0xb7:r=y;break;case 0xbb:r=y;wrap48=1;break;case 0xae:r=sx(x+y,56)>>1;break;case 0xaf:r=sx(x-y,56)>>1;break;case 0xb0:case 0xb1:r=x-y;wrap48=op==0xb1;break;case 0xb4:{int64_t x2=2*x,dv=y&M48,t=(f&16)?x2+dv:x2-dv;uint64_t u=(uint64_t)x2&((UINT64_C(1)<<57)-1);int64_t t56=sx(t,56);unsigned neg=t56<0,cy=(f&16)?(unsigned)((u+dv)>>57):(unsigned)(u>=(uint64_t)dv);set(o,50,(f&~0x7f8u)|((cy|(neg<<1)|((t56==0)<<2)|((t!=t56)<<3))<<3));r=k<4?t56|!neg:t56;break;}case 0xb2:r=x>y?x:y;break;case 0xb3:r=x<y?x:y;break;case 0xb8:r=-y;break;case 0xb9:{uint64_t q=y>=0?(uint64_t)y:(uint64_t)~y;int bl=q?64-__builtin_clzll(q):0;r=(y?47-bl:0)*INT64_C(16777216);break;}case 0xba:r=y<0?-y:y;break;case 0xbc:case 0xbd:case 0xbe:case 0xbf:if(!cond(f,s)){if(k<4){set(o,52+k,rd(d,52+k));set(o,56+k,rd(d,56+k));set(o,60+k,rd(d,60+k));}else set(o,k,rd(d,k));return 0;}r=op==0xbc?aval(d,k)-y:op==0xbd?y:op==0xbe?aval(d,k)+y:-y;break;default:return -1;}if(wrap48)r=sx((uint64_t)r,48);result(o,k,r);return 0;}
/* MAC decode: all C/D/E/F rows; products are latched before the move.
 * E and F share the same ALU-path encoding. D8 has two independent products. */
#define BIT(w,k) (((w)>>(k))&1u)
static int64_t mul(const Core*d,unsigned i,unsigned j,unsigned kind){
    if(kind==1)return 2*sx(rd(d,i),24)*(int64_t)rd(d,j);
    if(kind==2)return sx(2*(uint64_t)rd(d,i)*rd(d,j),49);
    return 2*sx(rd(d,i),24)*sx(rd(d,j),24);
}
static void addprod(Products*p,unsigned t,unsigned rst,unsigned sub,int64_t v,int steal){
    p->p[p->n++]=(Product){(int)t,(int)rst,steal,(int)sub,sub?-v:v};
}
static Products products(const Core*d,uint32_t w){
    Products p={0};unsigned maj=w>>24,b27=BIT(w,27),cl=(maj>>4)&3;
    if(maj<0xc0)return p;
    if(cl==0&&!b27){addprod(&p,BIT(w,21),BIT(w,23),BIT(w,22),mul(d,4+BIT(w,25),4+2*BIT(w,26)+BIT(w,24),0),1);}
    else if(cl==0){unsigned i,j;if(BIT(w,20)){i=4+BIT(w,18);j=6+BIT(w,19);}else{i=6+BIT(w,19);j=6+BIT(w,18);}addprod(&p,2+BIT(w,15),BIT(w,17),BIT(w,16),mul(d,i,j,0),0);}
    else if(cl==1&&!b27){int64_t v;if(BIT(w,25)){unsigned b20=BIT(w,20),b21=BIT(w,21),y=4+2*b21+BIT(w,24),x=4+BIT(w,23)+2*(b20&(1-b21)),z=6+BIT(w,22)-2*(b20&b21);v=2*sx(sx(rd(d,x),24)+(BIT(w,19)?-1:1)*sx(rd(d,z),24),24)*sx(rd(d,y),24);}else v=mul(d,4+2*BIT(w,22)+BIT(w,21),4+2*BIT(w,20)+BIT(w,19),BIT(w,24)?1:BIT(w,23)?2:0);addprod(&p,(w>>15)&3,BIT(w,18),BIT(w,17),v,1);}
    else if(cl==1){unsigned b23=BIT(w,23);if(!BIT(w,17))addprod(&p,BIT(w,24),BIT(w,26),BIT(w,25),mul(d,4+BIT(w,22),4+2*b23+BIT(w,21),0),1);addprod(&p,2+BIT(w,18),BIT(w,20),BIT(w,19),mul(d,6+BIT(w,16),(b23?4:6)+BIT(w,15),0),0);}
    return p;
}
static unsigned terms(uint32_t w,Term t[2]){
    static const unsigned ealu[8][2]={{0xa0,0xa1},{0xa2,0xa3},{0xb0,0xb1},{0xb2,0xb3},{0xa8,0xa9},{0xae,0xaf},{0xb8,0xb9},{0xba,0xbb}};
    unsigned maj=w>>24,cl=(maj>>4)&3,b27=BIT(w,27),n=0;
    if(cl==0&&!b27)t[n++]=(Term){0,2+(int)BIT(w,18),2-2*(int)BIT(w,17)+(int)BIT(w,15),2+(int)BIT(w,16),(int)BIT(w,19),(int)BIT(w,20)};
    else if(cl==0)t[n++]=(Term){1,(int)BIT(w,24),(int)BIT(w,22),2*(int)BIT(w,23)+(int)BIT(w,21),(int)((maj>>1)&3),0};
    else if(cl>=2){t[n++]=(Term){0,2+(int)BIT(w,18),2*(1-(int)BIT(w,23))+(int)BIT(w,15),2+(int)BIT(w,16),(int)BIT(w,19),(int)BIT(w,20)};t[n++]=(Term){2,(int)BIT(w,24),(int)BIT(w,22),2*(int)BIT(w,23)+(int)BIT(w,21),(int)ealu[(maj>>1)&7][BIT(w,17)],0};}
    return n;
}
static void land(Core*d,Writes*w){for(unsigned j=0;j<d->prod.n;j++){Product p=d->prod.p[j];result(w,p.t,p.p+(p.rst?0:aval(d,p.t)));}}
static int cyc(uint32_t w){return w>>24>=0x40&&w>>24<0x80?2:1;}
static void erase_loop(Core*d,int j){memmove(d->issued+j,d->issued+j+1,(--d->ni-j)*sizeof(Loop));}
static Loop *target(Core*d){return d->nl&&(d->loops[d->nl-1].role||d->loops[d->nl-1].live)?&d->loops[d->nl-1]:NULL;}
static void loads(Core*d){for(int j=0;j<d->ni;){Loop e=d->issued[j];if(e.saved&&e.arm<=d->cursor){erase_loop(d,j);for(int k=0;k<d->nl;k++)d->loops[k].live=0;e.role=1;e.start=e.succ;if(d->nl==4||e.start<0){fail(d,4);return;}d->loops[d->nl++]=e;}else j++;}}
static int loop_cycle(Core*d,unsigned pc,int n){for(int j=0;j<d->ni;j++){Loop*e=&d->issued[j];if(e->succ<0&&d->cursor<=e->arm-1&&e->arm-1<d->cursor+n)e->succ=pc+1;}loads(d);for(int j=0;j<d->ni;){Loop*e=&d->issued[j];if(e->push>d->cursor||e->saved){j++;continue;}e->saved=1;Loop*t=target(d);int saved=0;for(int k=0;k<d->nl;k++)saved+=!d->loops[k].role;int hit=t&&t->end==(int)pc;if(hit&&t->count==1){erase_loop(d,j);if(!saved&&t->role){t->role=0;return -1;}continue;}if(hit&&t->role&&saved>=2){fail(d,5);return -1;}if(t&&t->role){if(saved>=3){erase_loop(d,j);continue;}t->role=0;t->live=1;}j++;}loads(d);Loop*t=target(d);if(t&&t->end==(int)pc){if(t->count>1){t->count--;return t->start;}if(t->role){d->nl--;if(d->nl)d->loops[d->nl-1].role=1;}else t->live=0;}return -1;}
static void issue(Core*d,unsigned end,unsigned count){if(d->ni==4){fail(d,6);return;}d->issued[d->ni++]=(Loop){.end=end,.count=(count&4095)?count&4095:4096,.start=-1,.succ=-1,.push=d->cursor+2,.arm=d->cursor+3};}
static void branch(Core*d,unsigned t,unsigned shadow,int delayed){if(d->cursor<=d->slot||d->nb==4){fail(d,7);return;}int64_t due=d->cursor+shadow+1;d->br[d->nb++]=(Branch){due,t};d->last_cycle=d->cursor;d->last_due=due;d->last_word=d->prog[d->pc].word;if(delayed){if(d->slot<d->cursor+shadow)d->slot=d->cursor+shadow;}else d->squash=d->cursor+shadow;}
static void control(Core*d,uint32_t w,Writes*o){unsigned op=w>>24,b=(w>>16)&255,a=w&65535,c=(b>>1)&63;if(op>=0x3c&&op<=0x3f){op=0x3c;if(b>=0x80){if(b<0xc0)b=0x80;else{b&=~0x20u;if(b>=0xd0)b&=~7u;}}}switch(op){case 0x30:case 0x31:case 0x32:case 0x33:c=(w>>20)&63;load(o,c,norm(c,(uint32_t)sx(w,20)),c<4);return;case 0x34:case 0x35:case 0x36:if(op!=0x35)store(d,X,a,sx(b,8));if(op!=0x34)store(d,Y,a,op==0x35?sx(b,8):b&128?M24:0);return;case 0x37:store(d,IO,a,sx(b,8));return;case 0x38:if(b&1)store(d,b&128?Y:X,a,port(d,c));else{if(d->uf_valid&&d->steps-d->uf_step==1)d->uf_step=d->steps;load(o,c,mem(d,b&128?Y:X,a),c<4);}return;case 0x39:{unsigned k=(b>>1)&3;if(b&128){k=(unsigned[]){2,3,6,7}[k];if(b&1)store(d,IO,a,port(d,k));else load(o,k,mem(d,IO,a),k<4);}else if(b&1){uint64_t v=lng(d,k);store(d,Y,a,v>>24);store(d,X,a,v);}else{uint64_t hi=mem(d,Y,a);loadlong(o,k,(hi<<24)|mem(d,X,a));}return;}case 0x3a:if(b&128){if(w&0x400000)loadlong(o,(w>>20)&3,(uint64_t)sx(w,20));else set(o,8+((w>>19)&7),rd(d,8+((w>>16)&7))+w);return;}a=(a+rd(d,47))&65535;if(b&1)store(d,X,a,port(d,c));else load(o,c,mem(d,X,a),c<4);return;case 0x3b:if((b&0xc0)==0xc0){d->nl=d->ni=0;set(o,49,d->pc);set(o,51,rd(d,50));set(o,50,rd(d,50)&~4);if(d->pc+1>=NP){fail(d,8);return;}branch(d,d->prog[d->pc+1].word&65535,1,0);}else if(b&128){set(o,48,d->pc+2);branch(d,a,1,1);}else if(!(b&64)||cond(rd(d,50),b&7))branch(d,a,b&64?2:1,!(b&32));return;case 0x3c:if(b>=0xc0&&b<=0xc7){issue(d,a,rd(d,b&7));return;}if(b>=0xc8&&b<=0xcf){set(o,8+(b&7),rd(d,47)+a);return;}if(b==0xd0){set(o,47,rd(d,47)+a);return;}if(b==0x80){d->stopped=2;return;}if(b<0x40){set(o,49,d->pc+1);set(o,51,rd(d,50));set(o,50,rd(d,50)&~4);branch(d,a&7,1,0);return;}if(b<0x80){set(o,49,a);d->stopped=2;return;}if(b==0xd8){unsigned sub=(a>>8)&15,nn=a&255;switch(sub){case 0:branch(d,rd(d,8+(nn&7)),2,1);return;case 1:if(cond(rd(d,50),(nn>>3)&7))branch(d,rd(d,8+(nn&7)),2,1);return;case 2:set(o,48,d->pc+(d->pc+1<NP&&cyc(d->prog[d->pc+1].word)==2?2:3));branch(d,rd(d,8+(nn&7)),2,1);return;case 3:branch(d,rd(d,48),2,1);return;case 4:case 8:set(o,50,rd(d,51));branch(d,rd(d,49),sub==4?1:2,sub==8);return;case 5:case 6:set(o,50,sub==5?rd(d,50)|(1u<<(nn&15)):rd(d,50)&~(1u<<(nn&15)));return;case 7:d->stopped=1;return;default:return;}}fail(d,8);return;default:if(op>=0x20&&op<0x30)issue(d,a,(w>>16)&4095);else if(op>=0x20)fail(d,8);}}
/* Shared pair ports and MAC landing/steal behavior, from the reference
 * _alu_follow / _mac_follow. Writes are separate until final OR commit. */
static unsigned flags_add(int64_t x,int64_t y){int64_t t=x+y,r=sx(t,56);return (unsigned)(((x&M56)+(y&M56))>>56)|((r<0)<<1)|((r==0)<<2)|((t!=r)<<3);}
static unsigned steal_flags(Core*d,Product p,unsigned tr){int64_t base=p.rst?0:aval(d,tr);return p.sub?flags_s(base,-p.p):p.rst?5:flags_add(base,p.p);}
static int inpair(int a,int t){return a>=0&&a<4&&(a>>1)==(t>>1);}
static unsigned pj(unsigned t,unsigned r){return (t&2)|((t|r)&1);}
static uint64_t accmask(unsigned k){return (UINT64_C(1)<<(52+k))|(UINT64_C(1)<<(56+k))|(UINT64_C(1)<<(60+k));}
static void copywrites(Writes*d,const Writes*s,int overwrite){uint64_t m=overwrite?s->mask:s->mask&~d->mask;while(m){unsigned c=__builtin_ctzll(m);m&=m-1;d->v[c]=s->v[c];d->mask|=UINT64_C(1)<<c;}}
static void redirect_writes(Writes*w,unsigned a,unsigned b){if(a==b)return;uint64_t m=w->mask&accmask(a);for(unsigned c=52+a;c<=60+a;c+=4)if(m&(UINT64_C(1)<<c)){uint32_t v=w->v[c];w->mask&=~(UINT64_C(1)<<c);set(w,c-a+b,v);}}
static int iscmp(unsigned op){return op==0x82||op==0x83||op==0x92||op==0x93||op==0xa2||op==0xa3;}
static int alu_src(uint32_t w){unsigned op=w>>24;if(op==0x8b||op==0x9b||op==0xbb||op==0xb8||op==0xb9||op==0xba)return -1;return op>=0xbc?(w>>21)&7:(w>>18)&7;}
static int alu_follow(Core*d,uint32_t w,Writes*o){
    unsigned op=w>>24,k=(w>>21)&7,s=(w>>18)&7,ob=(w>>15)&7,n=d->prod.n;
    int sp=alu_src(w),sj=sp,steal=-1;unsigned tr[2];int64_t val[2];Writes cells={0},macc={0};
    for(unsigned j=0;j<n;j++){Product p=d->prod.p[j];tr[j]=p.t;if(!p.rst&&inpair(sp,p.t))tr[j]=sj=pj(p.t,sp);val[j]=p.p+(p.rst?0:aval(d,tr[j]));if(p.steal&&steal<0)steal=j;}
    if(op>=0xbc){int64_t x=aval(d,sj),y=aval(d,ob);result(&cells,k,!cond(rd(d,50),s)?x:op==0xbc?x-y:op==0xbd?y:op==0xbe?x+y:-y);}
    else if(alu(d,sj>=0&&sj!=sp?(w&~(7u<<18))|((unsigned)sj<<18):w,&cells))return -1;
    if(iscmp(op)){
        for(unsigned j=0;j<n;j++){Product p=d->prod.p[j];int64_t v=val[j];if(p.steal)set(&cells,50,(rd(d,50)&~0x7f8u)|(steal_flags(d,p,tr[j])<<3));else if(inpair(k,p.t)&&steal>=0)v=val[steal];else if(inpair(k,p.t)){int64_t x=aval(d,sj>=0&&s==(unsigned)sp?(unsigned)sj:s),y=aval(d,sj>=0&&ob==(unsigned)sp?(unsigned)sj:ob),i=sx(ob,3);if(op<0x90)y=i;else if(op<0xa0)y=i*INT64_C(16777216);v=op&1?(int64_t)(x&M48)-(int64_t)(y&M48):x-y;}result(&macc,p.t,v);}
    }else{
        if(steal>=0){if(op==0xb4)set(&cells,50,(rd(d,50)&~0x7f8u)|(steal_flags(d,d->prod.p[steal],tr[steal])<<3));if(cells.mask&~(UINT64_C(1)<<50)){cells.mask&=UINT64_C(1)<<50;result(&cells,k,val[steal]);}}
        for(unsigned j=0;j<n;j++){Product p=d->prod.p[j];if(k<4&&inpair(k,p.t)&&(cells.mask&accmask(k)))redirect_writes(&cells,k,pj(p.t,k));else result(&macc,p.t,val[j]);}
    }
    copywrites(&macc,&cells,1);*o=macc;return 0;
}
static int64_t view_acc(Core*d,unsigned k,const unsigned map[4]){return aval(d,k<4?map[k]:k);}
static int term_alu(Core*d,Term t,const unsigned map[4],Writes*out){
    /* Temporarily overlay only the three physical accumulator cells. The
     * worker owns the state and no outside observer reads during a grant. */
    uint32_t save[12];for(unsigned j=0;j<4;j++)for(unsigned k=0;k<3;k++)save[k*4+j]=d->c[52+k*4+j];
    for(unsigned j=0;j<4;j++)for(unsigned k=0;k<3;k++)d->c[52+k*4+j]=save[k*4+map[j]];
    int rc=alu(d,((unsigned)t.op<<24)|((unsigned)t.t<<21)|((unsigned)t.x<<18)|((unsigned)t.y<<15),out);
    for(unsigned j=0;j<4;j++)for(unsigned k=0;k<3;k++)d->c[52+k*4+j]=save[k*4+j];
    return rc;
}
static int64_t term_value(Core*d,Term t,const unsigned map[4]){int64_t x=view_acc(d,t.x,map),y=view_acc(d,t.y,map);if(t.kind==0){int64_t v=t.op?y-x:x+y;return t.half?sx(v,56)>>1:v;}switch(t.op){case 0:return x+y;case 1:return x-y;case 2:return sx(x+y,56)>>1;default:return sx(x-y,56)>>1;}}
static int64_t written_acc(Core*d,const Writes*w,unsigned k){uint64_t v=0;for(unsigned j=0;j<3;j++){unsigned c=52+4*j+k;uint32_t x=(w->mask&(UINT64_C(1)<<c))?w->v[c]:rd(d,c);if(j==2)x&=255;v|=(uint64_t)x<<(24*j);}return sx(v,56);}
static int mac_follow(Core*d,uint32_t w,Writes*out){
    Term ts[2];unsigned nt=terms(w,ts),n=d->prod.n,tr[2],maps[2][4];int64_t val[2];int steal=-1;unsigned landed=0;
    for(unsigned j=0;j<n;j++){tr[j]=d->prod.p[j].t;if(d->prod.p[j].steal&&steal<0)steal=j;}
    for(unsigned k=0;k<nt;k++){for(unsigned i=0;i<4;i++)maps[k][i]=i;int r=ts[k].kind==0?ts[k].y:ts[k].x;for(unsigned j=0;j<n;j++){Product p=d->prod.p[j];if(!p.rst&&inpair(r,p.t)){unsigned q=pj(p.t,r);tr[j]=q;maps[k][r]=maps[k][q];}}}
    for(unsigned j=0;j<n;j++){Product p=d->prod.p[j];val[j]=p.p+(p.rst?0:aval(d,tr[j]));}
    for(unsigned k=0;k<nt;k++){Term t=ts[k];int64_t v;if(t.kind==2){Writes ov={0};if(term_alu(d,t,maps[k],&ov))return -1;if(!(ov.mask&accmask(t.t))){if(steal>=0)set(&ov,50,(rd(d,50)&~0x7f8u)|(steal_flags(d,d->prod.p[steal],tr[steal])<<3));copywrites(out,&ov,1);continue;}v=written_acc(d,&ov,t.t);}else v=term_value(d,t,maps[k]);if(steal>=0&&t.kind!=0)v=val[steal];int coll=-1;for(unsigned j=0;j<n;j++)if(inpair(t.t,d->prod.p[j].t)){coll=j;break;}if(coll>=0){if(t.kind==0)v=val[coll];result(out,pj(d->prod.p[coll].t,t.t),v);landed|=1u<<coll;}else result(out,t.t,v);}
    for(unsigned j=0;j<n;j++)if(!(landed&(1u<<j))){Writes m={0};result(&m,d->prod.p[j].t,val[j]);copywrites(out,&m,0);}
    return 0;
}
static int step(Core*d){unsigned pc=d->pc;if(pc>=NP){fail(d,9);return 0;}Insn *ins=&d->prog[pc];uint32_t w=ins->word;unsigned op=w>>24;int n=cyc(w);d->steps++;int redir=loop_cycle(d,pc,n);if(d->stopped)return 0;unsigned next=redir<0?pc+1:(unsigned)redir;int due=-1;for(int j=0;j<d->nb;j++)if(d->br[j].due<=d->cursor+n&&(due<0||d->br[j].due<d->br[due].due))due=j;if(due>=0){Branch b=d->br[due];d->br[due]=d->br[--d->nb];if(redir<0||b.due>d->cursor+1){if(redir>=0){fail(d,10);return 0;}next=b.target;}}
if(d->cursor>d->squash&&d->cursor==d->last_cycle+1){uint32_t prev=d->last_word;unsigned pb=(prev>>16)&255,wb=(w>>16)&255,ps=(prev>>8)&15,ws=(w>>8)&15;int pctl=prev>>24>=0x3c&&prev>>24<=0x3f&&(pb&0xd8)==0xd8;int wctl=w>>16==0x3cd8; (void)wb;int two=(prev>>24==0x3b&&(pb&0xe0)==0x40)||(pctl&&(ps<=3||ps==8));if(two&&wctl&&(ws==5||ws==6)&&(w&15)==2){for(int j=0;j<d->nb;j++)if(d->br[j].due==d->last_due){d->br[j]=d->br[--d->nb];break;}}}
Writes a={0},b={0};Products newp={0};if(d->cursor<=d->squash){land(d,&a);commit(d,&a,&b);}else if(op<0x40){land(d,&a);control(d,w,&b);commit(d,&a,&b);}else if(op<0x80){land(d,&a);move(d,ins->m,&b);commit(d,&a,&b);a.mask=b.mask=0;d->offset=1;move(d,ins->opm,&b);commit(d,&a,&b);d->offset=0;}else if(op==0xb5){land(d,&a);move(d,ins->m,&b);commit(d,&a,&b);}else if(op>=0xc0){newp=products(d,w);move(d,ins->m,&b);if(mac_follow(d,w,&a)){fail(d,12);return 0;}commit(d,&a,&b);}else if(op<0xc0){move(d,ins->m,&b);if((d->prod.n?alu_follow(d,w,&a):alu(d,w,&a))){fail(d,12);return 0;}commit(d,&a,&b);}else{fail(d,12);return 0;}d->prod=newp;if(d->stopped)return 0;d->pc=next;d->cursor+=n;return n;}
/* Decode the 15-bit move field once when PRAM is written. Tables match
 * spudis/isa.py, including the two data-side ports and shared S cell. */
static Move mk(int op,int reg,int src,int sp,int ptr,int mode,int imm,int acc){return (Move){op,reg,src,sp,ptr,mode,imm,acc};}
static Move none(void){return mk(NOP,0,0,-1,-1,99,0,0);}
static const int upd3[8]={0,1,-1,2,-2,3,4,5},upd2[4]={0,1,3,5};
static const int xp_regs[32]={0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,56,57,58,59,52,53,54,55,24,25,26,27,60,61,62,63};
static const int xregs[4]={0,1,4,5},yregs[4]={2,3,6,7};
static Move half_decode(unsigned h,int y){
    const int*regs=y?yregs:xregs;
    static const int pairs[2][4][2] = {{{4,0},{0,4},{6,0},{2,4}},{{6,2},{2,6},{4,2},{0,6}}};
    if(h>>5==3){if(h&1){const int*p=pairs[y][(h>>1)&3];return mk(MOV,p[0]+((h>>4)&1),p[1]+((h>>3)&1),-1,-1,99,0,1);}return mk(IMM,regs[(h>>3)&3],0,-1,-1,99,sx(h>>1,2),1);}
    return mk(h>>6?ST:LD,regs[(h>>4)&3],0,y?Y:X,(y?24:8)+((h>>2)&3),upd2[h&3],0,1);
}
void spu_decode_move(unsigned m,Move out[2]){
    m&=0x7fff;out[0]=out[1]=none();if(m<0x4000){out[0]=half_decode(m>>7,0);out[1]=half_decode(m&127,1);return;}
    unsigned top=(m>>12)&3,k;Move v=none();
    if(top==0)v=mk(m&64?ST:XP_LD,xp_regs[(m>>7)&31],0,X,8+((m>>3)&7),upd3[m&7],0,!(m&0x800));
    else if(top==1){k=(m>>7)&31;k=k<16?k:48+(k-16);v=mk(m&64?ST:LD,k,0,X,47,99,(int)(m&63)-64,k<4);}
    else if(top==2){k=(m>>6)&63;v=mk(MOV,k,m&63,-1,-1,99,0,k<4);}
    else{unsigned sub=(m>>9)&7;if(sub==0)v=mk(m&64?LONG_ST:LONG_LD,(m>>7)&3,0,-1,8+((m>>3)&7),upd3[m&7],0,0);
        else if(sub==1)v=mk(m&32?ST:LD,yregs[(m>>6)&3],0,m&256?IO:Y,24+((m>>3)&3),upd3[m&7],0,1);
        else if(sub==2)v=mk(LEA,8+((m>>6)&7),47,-1,-1,99,(int)(m&63)-64,0);
        else if(sub==3)v=mk(LEA,8+((m>>6)&7),8+((m>>3)&7),16+(m&7),-1,99,0,0);
        else if(sub==4)v=mk(LEA,8+((m>>6)&7),8+((m>>3)&7),-1,-1,99,sx(m,3),0);
        else if(m<0x7d00){k=((m>>5)&63)-16;if(k>=20)v=mk(ACCIMM,k-20,0,-1,-1,99,sx(m,5),0);else{k=k<8?k:k<16?16+k-8:28+k-16;v=mk(IMM,k,0,-1,-1,99,sx(m,5),k<4);}}
        else if(m<0x7d80)v=mk(LEA,47,47,-1,-1,99,sx(m,7),0);
        else if(m<0x7e00)v=mk(LEA,24+((m>>5)&3),24+((m>>3)&3),-1,-1,99,sx(m,3),0);
        else{unsigned mm=m&255;if(mm<0x40)v=mk(LEA,24+((mm>>4)&3),24+((mm>>2)&3),28+(mm&3),-1,99,0,0);
            else if(mm<0x80)v=mk(CLR,0,0,X,8+((mm>>3)&7),upd3[mm&7],0,0);
            else{mm&=0x9f;if(mm<0x90)v=mk(ACCMOV,(mm>>2)&3,mm&3,-1,-1,99,0,0);else if(mm<0x98)v=mk(UPDATE,0,0,-1,8+(mm&7),4,0,0);else if(mm<0x9c)v=mk(UPDATE,0,0,-1,24+(mm&3),4,0,0);}}}
    out[0]=v;
}
void spu_decode(uint32_t w,Insn*out){out->word=w;out->m[0]=out->m[1]=out->opm[0]=out->opm[1]=none();if(w>>24>=0x40)spu_decode_move(w&0x7fff,out->m);if(w>>24>=0x40&&w>>24<0x80)spu_decode_move((w>>15)&0x7fff,out->opm);}
Core *spu_new(void){Core*d=calloc(1,sizeof(Core));if(d){d->squash=d->slot=d->last_cycle=d->last_due=-100;d->latency=2;}return d;}
void spu_free(Core*d){free(d);}
void spu_start_pc(Core*d,unsigned pc){d->pc=pc;}
int spu_bus_latency(Core*d,unsigned cycles){if(!cycles||cycles>65536)return -1;d->latency=cycles;return 0;}
void spu_insn(Core*d,unsigned a,const Insn*i){if(a<NP)d->prog[a]=*i;d->idle=0;}
void spu_word(Core*d,unsigned a,uint32_t w){if(a<NP)spu_decode(w,&d->prog[a]);d->idle=0;}
int spu_program(Core*d,const uint32_t*p,unsigned n){if(n>NP)return -1;for(unsigned i=0;i<n;i++)spu_decode(p[i],&d->prog[i]);return 0;}
void spu_set(Core*d,unsigned sp,unsigned a,unsigned v){if(sp==X&&a<NX)d->x[a]=v&M24;else if(sp==Y&&a<NY)d->y[a]=v&M24;else if(sp==IO&&a<65536)d->io[a]=v&M24;d->idle=0;}
void spu_load(Core*d,unsigned sp,const uint32_t*p,unsigned n){unsigned lim=sp==X?NX:sp==Y?NY:65536;if(n>lim)n=lim;uint32_t*q=sp==X?d->x:sp==Y?d->y:d->io;memcpy(q,p,n*4);}
uint32_t spu_get(Core*d,unsigned sp,unsigned a){return sp==X&&a<NX?d->x[a]:sp==Y&&a<NY?d->y[a]:sp==IO&&a<65536?d->io[a]:0;}
uint32_t spu_cell(Core*d,unsigned c){return c<64?rd(d,c):0;}
void spu_setcell(Core*d,unsigned c,unsigned v){if(c<64){Writes w={0},z={0};set(&w,c,v);commit(d,&w,&z);}}
void spu_read_done(Core*d,unsigned val,unsigned ctrl){d->io[0xff5a]=val>>16;d->io[0xff5b]=val&65535;d->io[0xff5c]=ctrl&~1;d->pending=0;d->bus_due=0;d->transfers++;d->idle=0;}
/* Budget is DSP cycles. Effects are returned in program order. BT writes
 * use a provisional two-cycle delay; reads are a callback boundary. */
unsigned spu_run(Core*d,unsigned budget){
    d->ne=0;d->granted+=budget;d->unserved=0;
    if(d->stopped)return 0;
    unsigned available=budget+d->credit;d->credit=0;
    if(d->idle){d->cycles+=available;d->cursor+=available;return 0;}
    unsigned used=0;
    while(used<available&&d->ne<MAXE-16&&!d->stopped){
        if(d->pending&&d->bus_due<=d->cursor){
            if(d->pending==1){effect(d,BT_READ,d->addr,d->ctrl,d->width);break;}
            unsigned mask=d->width==4?UINT32_MAX:(1u<<(8*d->width))-1;
            effect(d,BT_WRITE,d->addr,d->val&mask,d->width);d->pending=0;
            d->io[0xff5c]=d->ctrl&~16;effect(d,IO,0xff5c,d->io[0xff5c],0);d->transfers++;
        }
        if(d->pc<NP&&(unsigned)cyc(d->prog[d->pc].word)>available-used){d->credit=available-used;break;}
        int n=step(d);if(!n)break;used+=n;
        /* Exact quiescent unconditional self-loop. Host stores wake it. */
        if(d->pc<NP&&d->prog[d->pc].word==(0x3b200000u|d->pc)&&!d->prod.n&&!d->nl&&!d->ni&&!d->pending&&!d->nb&&d->cursor>d->squash){d->idle=1;d->uf_valid=0;break;}
    }
    d->executed+=used;d->cycles+=used;
    if(d->idle){d->cycles+=available-used;d->cursor+=available-used;}
    else if(!d->stopped&&!d->credit)d->unserved=available-used;
    return d->ne;
}
const Effect *spu_effects(Core*d){return d->e;}
/* Stable scalar stats API; struct layout remains private. */
uint64_t spu_stat(Core*d,unsigned k){switch(k){case 0:return d->cycles;case 1:return d->executed;case 2:return d->granted;case 3:return d->transfers;case 4:return d->pc;case 5:return d->stopped;case 6:return d->error;case 7:return d->fault_word;case 8:return d->steps;case 9:return d->reads[X];case 10:return d->reads[Y];case 11:return d->reads[IO];case 12:return d->writes[X];case 13:return d->writes[Y];case 14:return d->writes[IO];case 15:return d->idle;case 16:return d->unserved;case 17:return d->credit;case 18:return d->latency;default:return 0;}}
