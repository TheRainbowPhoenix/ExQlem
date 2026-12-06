#include "exw.h"
extern volatile u32 hits, spc, seen, side;
extern void t_pre(void), t_post(void), t_slot(void), dbh(void);
extern char t_pre_l1[], t_post_l[], t_slot_br[], t_slot_tgt[], t_mask[], vtab[];

#define UBC(o) (*(volatile u32 *)(0xff200000 + (o)))
#define CCMFR 0x600
#define CBCR  0x620

static void arm(int ch, void *car, u32 camr, int post)
{
    u32 b = ch ? 0x20 : 0;
    UBC(b + 0x08) = (u32)car;
    UBC(b + 0x0c) = camr;
    UBC(b + 0x04) = (1u << 13) | (post ? 2 : 0) | 1;   /* _1 | PCB | BIE */
    UBC(b + 0x00) = (1u << 4) | (1u << 1) | 1;         /* ID=fetch, RW=read, CE */
}

static void reset_case(void) { hits = spc = seen = side = 0; UBC(0) = UBC(0x20) = 0; UBC(CCMFR) = 0; }

void _main(void)
{
    scif_init();
    puts_("UBC test\n");
    __asm__ volatile("ldc %0, dbr" :: "r"(dbh));
    UBC(CBCR) = 1;                                   /* UBDE: break vectors to DBR */

    reset_case(); arm(0, t_pre_l1, 0, 0); t_pre();
    check("pre-break hits once", hits == 1);
    check("pre-break SPC == break address", spc == (u32)t_pre_l1);
    check("CCMFR.MF0 set", (UBC(CCMFR) & 3) == 1);
    UBC(CCMFR) = 0;
    check("CCMFR cleared by writing 0", UBC(CCMFR) == 0);

    reset_case(); arm(0, t_post_l, 0, 1); t_post();
    check("post-break hits once", hits == 1);
    check("post-break SPC == next insn", spc == (u32)t_post_l + 2);
    check("post-break insn executed first", seen == 1);

    reset_case(); arm(0, t_slot_br, 0, 1); t_slot();
    check("post-break on delayed branch lands on target", hits == 1 && spc == (u32)t_slot_tgt);

    reset_case(); arm(1, t_mask, 0xf, 0); ((void (*)(void))(t_mask + 6))();
    check("channel 1 + CAMR mask", hits == 1 && spc == (u32)t_mask + 6 && (UBC(CCMFR) & 3) == 2);

    reset_case(); UBC(CBCR) = 0;
    __asm__ volatile("ldc %0, vbr" :: "r"(vtab));
    arm(0, t_pre_l1, 0, 0); t_pre();
    check("UBDE=0 vectors through VBR+0x100", hits == 1 && spc == (u32)t_pre_l1);

    reset_case(); t_pre();
    check("disabled channel does not break", hits == 0);
    done("UBC");
}
