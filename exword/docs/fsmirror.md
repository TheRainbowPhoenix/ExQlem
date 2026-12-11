# Host filesystem mirror (`fsmirror=`)

Boots the stock XD-A8500 ROM without a NAND dump by serving its user volumes
`\\drv0` and `\\data0` from host directories.

    qemu-system-sh4eb -machine exword,rom=ROM32A.BIN,fsmirror=DIR \
        [,fsmirror-overlay=OVL][,nand=...] -display sdl

* `DIR` holds `DRV0/` and `DATA0/` (case-insensitive).  It is never written.
* Guest writes (settings, bookmarks) are copy-on-write into `OVL`
  (default `DIR/_overlay`) and survive restarts.
* `\\sys0` is already inside the ROM and `\\crd0` is the emulated SD card
  (`sd=`); both keep running the original firmware code.
* Keep the blank NAND options (`nand=`, `nand-class=6`, `nand-spb=1024`,
  `nand-id=0x98d7000200`): the firmware still probes the chip at boot.

## How it works

The ROM is RAM backed.  At start-up `hw/sh4/exword_fsmirror.c` replaces the first
12 bytes of the file API (File_Open, FindFirst/Next/Close, Read, Write, Seek,
Size, Close) and of four NAND health checks with a stub that loads a word from
a device register (0x04ce0000, one word per hook) and jumps to it.  The device
runs the call on the host, reading the arguments from the guest registers, and
returns either a bare `rts` (handled, result in r0) or the address of an
untouched copy of the original function (not ours: `\\sys0`, `\\crd0`).

Limits: file-API level, not NAND/FTL emulation; the hook table is for one ROM
build and is verified at start-up (QEMU refuses to start on another ROM).

## Tools

* `exword/tools/mksd.py out.img file[=NAME] ...` builds an SD image with an MBR
  (the ROM's SD stack needs a partition table).
* `exword/tools/fsmirror_test.py` boots with a mirror and checks the screen.

## SD card OS update (test menu > 8 OS UPDATE > SDCARD)

Put `UPDADN2.BIN` in the card's root.  The loader tries `UPDADNZ.BIN` ... down
to `UPDADN2.BIN` and runs the module at its header's entry (0x8c190000).
