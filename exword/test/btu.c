#include "exw.h"
#include "btu_real/btu.h"
#include "btu_real/probes.h"
/*
 * Runs the real-device BTU driver and probe set (btu_real/, taken from the
 * working EX-word port of cpjvm-rs) on the emulated J_JP + registers.
 */
static btu_t hw;

void _main(void)
{
    unsigned passed = 0;

    scif_init();
    puts_("BTU test (real-device driver)\n");
    check("btu_start: MMIO verify", btu_start(&hw));
    check("control == 0xC0000040", btu_control() == 0xC0000040u);
    for (unsigned i = 0; i < probe_case_count; i++) {
        probe_result_t r = probe_run(&hw, &probe_cases[i]);
        check(probe_cases[i].name, r.ok);
        if (!r.ok) {
            puts_("  kind="); puthex(r.ctx.kind); puts_(" pc+=");
            puthex(r.ctx.out_r11 - (u32)probe_cases[i].bytes); puts_(" sp=");
            puthex(r.ctx.out_r13); puts_(" r0="); puthex(r.ctx.out_r0);
            puts_(" top="); puthex(r.top); puts_("\n");
        }
        passed += r.ok;
    }
    btu_stop(&hw);
    check("btu_stop restores control", btu_control() == 0);
    done("BTU");
}
