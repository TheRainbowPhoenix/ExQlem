# XD-A8500 stock ROM boot status (ExQlem exword machine)

## Works
* Splash, first-boot wizard, normal menu (Library / main menu), version screen,
  hidden TEST MENU and the SD card OS update screen.
* Normal boot needs only a blank NAND plus `fsmirror=` (see fsmirror.md).
* SD update: `UPDADN2.BIN` in the SD root (MBR + FAT32, `tools/mksd.py`) is
  found and run by the ROM's own loader (test menu > 8 > SDCARD).
  - A8500 module (287628 bytes, identical to the ROM's own copy): "MODULE 2 .. OK", runs.
  - 344 byte test module: runs, draws a white triangle.
  - Neptune loader (NTOS_SH4, branch neptune; CI artifact md5 c9727125...,
    bit-identical to a local source build): Boot Manager appears and detects
    "EX-word XD-A8500"; the kernel then stops in smss.exe with
    UNEXPECTED_INTERRUPT, event 0xAA0 (RTC periodic interrupt PRI), PC 8C20919E.
    The ROM leaves the RTC periodic interrupt enabled; the Neptune kernel
    needs to disable RTC interrupts (RCR2 PES/PRI) or install a handler for 0xAA0.

## Model fixes (hw/sh4/exword.c)
LCD bus accepts DMAC 8-byte bursts (nothing was drawn before); NAND ready pin,
ID read, FIFO offsets, FLCTL<->RAM DMA, ECC RAM; EX-word key matrix, KIUSTATEREG,
key release flag and standby wake.

## Not working / blockers
1. Power-off key chord (Power+Back+PageUp -> version dialog -> Right,Right,Confirm)
   not reproduced.  With a blank NAND the first-boot wizard restarts after every
   power cycle (settings are in the overlay only if the ROM writes them there).
   The test menu was reached by writing 0xca07 to 0xfd800420 (gdb) instead.
2. The mirror is file-API level, not NAND/FTL emulation, and is tied to this ROM
   build (checked at start-up).  A NAND dump or the FTL/volume layout
   (CASIOPVOS600 header) is needed for real NAND emulation.
3. The repo selftests were not run (no sh-elf-gcc here to build exword/test ELFs).
4. ROM file table (~0x460ec0, 0x20-byte rows): the offset/size fields of a row
   belong to the NEXT row's name.  UPDADN2.BIN is at 0xb3b910, 0x4638c bytes.
