# CY443 RTC and NAND bring-up

This branch is based on 91d256b. It intentionally does not touch the keyboard or buzzer.

## Firmware evidence

- RTC_SetDateTime stops START, asserts RESET, writes the BCD year/month/day/weekday/hour/minute/second and starts again. Factory clock test (CY443 80078232) sets 2009-01-01 00:00:00 and enables CIE. Previous model discarded all seven calendar writes and never raised CUI. New model stages the stopped counters and commits a date on START, provides carry flags/IRQ and keeps periodic wake behavior.
- NAND read routine 80053892 waits for FLTRCR.TREND and both CHCR0.TE and CHCR1.TE. Baseline with erased NAND: PC 800539b4, channel 0 SAR A4CC0050, channel 1 SAR A4CC0060, DTCR1=4, CHCR1=00204819. Main and spare are independent 512 and 16 bytes per sector. Previous DMA copied interleaved data, missed spare FIFO entirely. New code uses the same cursors as PIO and completes each DMAC channel independently.
- Existing NAND image layout remains linear 528-byte sectors. No fake NAND filesystem or guest success patch. Factory testing requires a disposable NAND image.

## Limitations

RTC ADJ rounding, alarm match generation, exact periodic divider phase after RESET, and electrical timing are not implemented/validated. NAND ECC calculation, bad-block behavior, hardware timings and complete command-access mode are not validated. Actual factory menu results must be recorded separately from CI.
