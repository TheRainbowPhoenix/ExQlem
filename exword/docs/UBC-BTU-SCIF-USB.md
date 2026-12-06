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

## BTU (Java bytecode unit, `J_JP @Rn`, regs at 0xA4170000)

Off by default (the SH7305 never had it as far as we know): `-machine exword,btu=on`.
Without it `0x4n3B` is an illegal instruction (0x180), like real silicon.

There is no BTU code in RuK, so this model is derived from the A5407CA firmware
(BTU-Research): the hand-off stub at 0x80038000, the init at 0x800769B8 and the table at
0x8003807C.

ABI used by the firmware (and by the model):

| reg | meaning |
|-----|---------|
| Rn (R11) | bytecode pointer; on hand-back it points at the bytecode the unit would not do |
| R12 | table of 32-bit code addresses, indexed by opcode: where to continue on hand-back |
| R13 | next free operand slot (ascending 32-bit slots; the stub adds 4 on entry and subtracts 4 on exit) |
| R14 | locals base (32-bit slots, `local[i]` at R14+4*i) |
| +0x04 | signature, reads 0x000EDCBA |
| +0x0C/+0x10/+0x14 | config words (16-bit): firmware writes 3, 2, 2 |
| +0x18 | budget, the stub writes `r7+1` before `J_JP` |
| +0x1C | budget left (read-only); the default hand-back does `r0 = [+0x1C]-1; if r0<=0 -> yield (R11=0, pc saved)` |

The unit never "returns" to the instruction after `J_JP`: it always branches to
`[R12 + 4*opcode]` (budget exhausted: entry 0).

**What the table tells about hardware support.** The 256-entry table in the firmware has
three kinds of entries: 144 opcodes point at the stray default `0x80038074`, 87 point
straight at the give-back path `0x80038048`, and 25 have their own assist code that finishes the
bytecode in software and re-enters with `J_JP @R11` (`ldc`, `ldc_w`, `ldc2_w`, `aastore`,
`dup2_x1/x2`, the six `*return`, `monitorenter/exit`, and `0xD0..0xDE` VM-private ones).
The 87 direct give-backs are exactly the float/double arithmetic, conversions, `get/put*`,
`invoke*`, `new*`, `checkcast`, `instanceof`, ... The 144 + 14 assisted standard ones = 158,
next to the published "159 basic bytecodes". This is an *inference* from the firmware table,
not documentation, but it is the first per-opcode list that comes from the ROM itself:
the 144 "native" opcodes are

    nop aconst_null iconst_* lconst_* fconst_* dconst_* bipush sipush
    iload..aload (+_0..3) iaload..saload istore..astore (+_0..3) iastore..sastore(not aastore)
    pop pop2 dup dup_x1 dup_x2 dup2 swap iadd ladd isub lsub imul lmul idiv irem ineg lneg
    ishl lshl ishr lshr iushr lushr iand land ior lor ixor lxor iinc i2l l2i i2b i2c i2s lcmp
    ifeq..ifle if_icmp* if_acmp* goto jsr ret arraylength ifnull ifnonnull   (+ 0xCB..0xCF)

**What the model executes.** Only a subset (it has no object/array model and no long/double
slot layout): constants, int/ref/float-bit local loads and stores, pop/dup/dup_x1/swap, int
add/sub/mul/div/rem/neg/shifts/logic, `iinc`, `i2b/i2c/i2s`, all `if*` / `if_icmp*` /
`if_acmp*` / `goto` / `ifnull` / `ifnonnull`. Every other opcode (and `idiv/irem` by zero)
is handed back through the table, which the real protocol always allows. Hand-back leaves
operand stack and locals consistent, so a software VM (JBlend or your own) can finish the op
and re-enter. Exceptions inside the unit, `jsr/ret`, arrays and long/double are future work.

Side facts for whoever continues: init also sets bit 0 of the byte at 0xA415FF82
(module enable/standby) and writes 0xD0002040 to +0x00 and 0x6187 to +0x08; those
registers just latch here.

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
