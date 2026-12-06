#include "exw.h"
/* SCIF test: banner, then echo every received byte +1 (host checks the round trip) */
void _main(void)
{
    scif_init();
    puts_("SCIF READY\n");
    for (int n = 0; n < 4; n++) {
        int c = getc_();
        putc_(c + 1);
    }
    puts_("\nSCIF DONE\n");
    for (;;) { }
}
