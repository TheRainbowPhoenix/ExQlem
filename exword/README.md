# qemu `exword` machine (Casio EX-word XD-A8500 / D6600, SH7305, big endian)

Applies to QEMU 10.1.0 (`sh4eb-softmmu`). Adds machine `exword`:

    patch -p1 < exword-qemu-10.1.0.patch      # from the qemu source root
    # (tests/meson.build: comment out subdir('fp') if you can't fetch berkeley-softfloat-3)
    mkdir b && cd b && ../configure --target-list=sh4eb-softmmu --disable-docs && ninja

Run the firmware from the dump (ROM32A/RAM16A/RS64KA/XRAM8A/YRAM8A/IL16KA.BIN in one dir):

    qemu-system-sh4eb -machine exword,dump=/path/_CN_DUMP -display gtk
    qemu-system-sh4eb -machine exword,rom=/path/ROM32A.BIN          # ROM only, cold RAM

Run a bare-metal ELF directly (RAM at 0x8c000000, SR=MD|IMASK15, no ROM start):

    qemu-system-sh4eb -machine exword -kernel prog.elf

Screenshots / touch: `screendump x.ppm` in the monitor; absolute pointer = touch
(mouse button = pen). `tools/qlib.py` drives it (tap(x,y), shot(), hmp()).
Console shows the panel rotated 180 deg like clemu screenshots; pointer coordinates are
mapped back to GRAM orientation.  Debug: `-gdb tcp::1234 -S` + gdb-multiarch
(`set architecture sh4a`, `set endian big`), `-d unimp,guest_errors`, env `EXW_TRACE=1`.


## UBC, BTU, serial, USB

See [docs/UBC-BTU-SCIF-USB.md](docs/UBC-BTU-SCIF-USB.md). Quick start:

    exword/test/build.sh                                   # bare-metal self-tests (sh4-linux-gnu-gcc)
    exword/tools/selftest.py --qemu b/qemu-system-sh4eb    # serial, ubc, btu, usb

    -machine exword,btu=on                    # decode the Java BTU hand-off instruction J_JP @Rn
    -serial stdio                             # SCIF0
    -chardev socket,id=usb0,...,server=on -machine exword,usbbridge=usb0   # USB cable


## Storage (SD card, NOR / Fugue fls0)

See [docs/STORAGE.md](docs/STORAGE.md).

    -machine exword,sd=card.img                      # SDHC card in the SDHI slot
    -machine exword,nand=nand.img                    # raw NAND (linear 528-byte sectors, nand-class/nand-spb) behind FLCTL, see docs/STORAGE.md
    -machine exword,nor=flash.nor,nor-size=64        # persistent CFI NOR (tools/mkflash.py, tools/mkfugue.py)
    -machine exword,nor-size=64,rom=OS.bin,fls0=fugue.bin

## classpad machine

`-machine classpad` selects the fx-CP400 / ClassPad II board profile in the same binary
(320x528 LCD, I2C touch chip at 0x80, keyboard matrix, 64 MiB NOR). See `docs/CLASSPAD.md`.
Tests: `tools/selftest.py --machine classpad` and `tools/cptest.py`.
