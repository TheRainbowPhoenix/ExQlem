# classpad machine (Casio fx-CP400 / ClassPad II, SH7305)

One binary, two machines: `qemu-system-sh4eb -machine exword` and `-machine classpad`.
`classpad` is the same SH7305 core, serial, USB, SDHI and NOR/Fugue storage as `exword`, with the
CP400 board profile. Reference for the board details is clemu (`crates/clemu`, `scripts/harness.py`),
not the EX-word code.

| | exword | classpad |
|---|---|---|
| Panel | R61523, shown rotated 180 deg, 528x320 at GRAM y+40 | R61523 @0x14000000, **320x528 upright**, LCD RAM 400x640, visible at x+40 |
| Touch | I2C slave 0x90 (AD7843-like cmds 0xC4/0xD4), pen on PL0 + PRDR5 | I2C slave **0x80**: reg 0x84 = x,y,z,... (16-bit BE, value<<4), reg 0x68 = 0x42 / 0x43 (pen), 0xA8 = convert, other regs echo writes. Pen on **PRDR bit5 only** |
| Calibration | x = 0x7e+px*0x689/256 | x = px*0x9e5/256+0x1b8, y = py*0x660/256+0x104 (clemu) |
| Keys | not wired | KEYSC KIU matrix from the host keyboard (clemu map: arrows, digits, Enter=EXE, End=ON/Clear, Ctrl, Shift, X/Y/Z/W/R/E ...) |
| USB cable pins | no cable | PH4 / PQ0 / PU1 read LOW (active) while the USB bridge is connected |
| NOR | 32 MiB default | **64 MiB** default (`fls0` Fugue volume at 0x1A20000 as on the CP400) |
| Storage | NAND + SD | no NAND; SD (`sd=`), NOR (`nor=`), `fls0=` overlay |

## Usage

```sh
# run a bare-metal / HH3 test kernel, scan RGB565-BE VRAM out of RAM (no LCD driver needed)
qemu-system-sh4eb -M classpad,vram=0x0c000000 -kernel boot.elf -serial stdio
# real ClassPad OS from a persistent NOR image (fw padded to 64 MiB with 0xFF)
qemu-system-sh4eb -M classpad,nor=cp-nor.img -serial stdio
# ClassPad OS + SD card + USB bridge
qemu-system-sh4eb -M classpad,nor=cp-nor.img,sd=card.img -chardev socket,id=usb0,path=/tmp/usb.sock,server=on,wait=off -machine classpad,usbbridge=usb0
```

`vram=<phys addr>` makes the console scan out a 320x528 RGB565 big-endian framebuffer from RAM.
That is what the `pythonextra-nativetest` synthetic firmware uses (VRAM at 0x8c000000 = phys
0x0c000000), so `-M classpad,vram=0x0c000000` replaces `-M exword` in `tools/run.py`; the screenshot
(`screendump`) then shows the real frame. Without `vram=` the console shows what the guest sent
through the LCD controller.

## Status

* Verified (tests `exword/test/cp.c` + `exword/tools/cptest.py`): LCD window/pixel stream through the
  controller shows 320x528 upright; `vram=` scan-out; touch chip over the SH I2C (host mouse ->
  x/y/z, status 0x43 while pressed); pen on PRDR bit5; EXE key via KEYSC. The machine-independent
  selftests (serial, ubc, btu, sd, fat, norfl) pass on `classpad` too.
* Stock OS: the 22 MiB `fw3070.bin` placed in a 64 MiB `nor=` image boots to the CLASSPAD logo.
  Loaded with `rom=` instead (RAM-backed ROM) it shows "DRIVER INITIALIZE ERROR": the flash driver
  needs the real CFI NOR.
* Not modelled yet: FAS (BCD unit, 0x04CB0000) and ECCU (0xFD000000) from clemu, the CS1 floating bus,
  CP400 ADC/battery values, the first-boot touch calibration flow (not checked), DSP opcodes, SPU.
  HH3 apps run through a synthetic OS (nativetest) do not need them.
