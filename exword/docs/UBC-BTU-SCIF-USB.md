# exword machine: UBC, BTU, serial (SCIF) and USB

Everything here is covered by `test/*.c` + `tools/selftest.py` (run `test/build.sh` first).

    tools/selftest.py --qemu build/qemu-system-sh4eb        # serial ubc btu usb

## UBC (User Break Controller, 0xFF200000)

Instruction-fetch breaks on channel 0 and 1, "before" and "after" (CRR.PCB), CAMR address
masks, CCMFR match flags (write 0 to clear), CBCR.UBDE (vector through DBR instead of
VBR+0x100). EXPEVT is 0x1E0; SPC/SSR/SGR are saved like any other exception, so
gint's `ubc_dbh` and hollyhock's `BreakpointHandlerStub` (`stc sgr,r15 ; rte`) work as-is.

* Implemented in the CPU core (`target/sh4`): while a channel is armed, TBs carry
  `TB_FLAG_UBC` and call `helper_ubc_fetch` before every instruction. Nothing is added to
  TBs while no channel is armed.
* "After" breaks are taken before the *next* instruction; for a delayed branch that is
  after the delay slot, on the branch target (documented model behaviour, not measured on HW).
* Breaks are ignored while SR.BL=1.
* Not implemented: operand-access (data) breaks, ASID match, CDR1/CETR1 matching (registers are latched).
* Register offsets follow gint's `mpu/ubc.h`: CCMFR = +0x600, CBCR = +0x620.
  **RuK's `ruk/jcore/ubc.py` uses +0x5C0 / +0x5DC, which does not match gint** (gint's
  `pad(0x5c4)` after CETR1 at +0x38 puts CCMFR at 0x3C+0x5C4 = 0x600).

## BTU (Java bytecode unit, `J_JP @Rn`, regs at 0xFF280000)

Off by default: `-machine exword,btu=on`. Without it `0x4n3B` is an illegal instruction (0x180).

The model follows the contract of a driver that works on a real EX-word (cpjvm-rs `btu.rs`,
`exword/test/btu_real/`), and the self-test runs that driver and its 8 probes unmodified.
(An earlier version was built from the SH3 A5407CA firmware, which is a different chip:
registers at 0xA4170000 and R11 as the entry register. That was wrong for the SH7305.)

| item | behaviour |
|------|-----------|
| entry | `J_JP @R1`: R1 = bytecode address, the unit keeps the Java PC in R11. R14 = locals base (`local[i]` at R14+4i), R13 = next free operand slot (ascending), R12 = `&handler[1]`, R10 = 0 |
| trap | opcode not done in hardware: R0 = 0, R11 = address of that opcode, R13 = operand stack, jump to `[R12 + 4*opcode]` |
| event | `idiv`/`irem` by zero: R0 = 4, R11 = address of the opcode, operands left on the stack, jump to `[R12 - 4]` |
| long | two slots, high word first (lower address) |
| +00 | control: bit31 enable, bit30 countdown, bit6 jsr/ret to software (driver uses 0xC0000040). With bit31 clear `J_JP` is a no-op |
| +04 / +08 | 0x000EDCBA / 0x7198 (latched) |
| +0C / +10 | array payload / length offset in words (driver: 2 / 1) |
| +18 / +1C | countdown (writing +18 reloads +1C); each native bytecode decrements it |
| +44 / +48 | latched (0x0000FFCC / 0xCFCDCECB) |

Native in the model: constants (int/long/float/double), int/long/float/double/ref local loads
and stores, pop/pop2/dup/dup_x1/dup_x2/dup2/swap, int and 64-bit add/sub/mul/neg/shifts/logic
(not ldiv/lrem), `idiv/irem`, `iinc`, `i2l/l2i/i2b/i2c/i2s`, `lcmp`, all `if*`/`if_icmp*`/
`if_acmp*`/`goto`/`ifnull`/`ifnonnull`, and word arrays (`iaload/faload/aaload`,
`iastore/fastore`, `arraylength`; null or out of range traps).

Not verified on silicon, chosen so a software VM stays correct: the countdown reaching 0 traps
at the next opcode (like an unsupported one); byte/char/short/long/double arrays, `aastore`,
switches, `jsr/ret`, invoke, fields, `new`, exceptions and any event other than 4 trap instead.
Hand-back always leaves stack and locals consistent, so software can finish the opcode and
re-enter with `J_JP`.

## SCIF0 serial (0x04410000, INTEVT 0xC00)

Register semantics follow clemu's `scif.rs`: 16-byte RX FIFO with RTRG, instant TX
(TDFE/TEND always set), SCSCR TIE/RIE/TEIE interrupt rule, SCFSR write-0-to-clear. It is
wired to `-serial` index 0, so any chardev works:

    qemu-system-sh4eb -machine exword,dump=... -serial stdio
    qemu-system-sh4eb -machine exword -kernel x.elf -serial tcp:127.0.0.1:4444,server=on,wait=on

Not modelled: baud-rate timing, break, parity/framing errors, the other SCIF channels.

## USB function controller (0x04d80000, INTEVT 0x620)

R8A66597/USBHS-style register file as used by gint (`mpu/usb.h`) and the CE driver:
SYSCFG/SYSSTS/DVSTCTR, INTENB0/INTSTS0 (DVSQ, CTSQ, VALID, write-0-to-clear), BRDY/BEMP/NRDY
status+enable, DCP control pipe with USBREQ/USBVAL/USBINDX/USBLENG, CFIFO/D0FIFO/D1FIFO with
BIGEND and 8/16/32-bit ports, pipes 1-9 (PIPECFG type/dir/epnum, MAXP, PIPEnCTR PID/ACLRM),
SET_ADDRESS handled in "hardware", SET_CONFIGURATION -> DVSQ=3 when the firmware sets CCPL.

The cable is a chardev: `-chardev socket,id=usb0,host=127.0.0.1,port=5555,server=on,wait=off
-machine exword,usbbridge=usb0`. Wire protocol (frames `type:u8 len:u16be payload`):

    host->dev  01 RESET | 02 SETUP[8] | 03 OUT[ep,data] | 04 INREQ[ep,max:u16]
    dev->host  81 IN[ep,data] | 82 STALL[ep] | 83 ACK[ep]

`tools/usbhost.py` is the Python host (control/bulk transfers) and `tools/usbtest.py`
enumerates `test/usb.elf` (descriptors, SET_CONFIGURATION, vendor control, bulk echo).
It maps 1:1 onto URBs, so a USB/IP shim can sit on top later.

Validation caveat: the controller was tested against a driver written for this model, not
yet against gint-exword's `src/usb` or the stock firmware's driver. Isochronous/interrupt
pipes, NRDY, SOF/suspend/resume and double buffering are not modelled.
