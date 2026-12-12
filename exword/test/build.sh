#!/bin/sh
# Build the bare-metal self-tests with a big-endian SH4A no-FPU toolchain.
# SH_CC is deliberately independent of CC (which builds the host emulator).
set -e
cd "$(dirname "$0")"
SH_CC=${SH_CC:-sh-elf-gcc}
command -v "$SH_CC" >/dev/null || { echo "Missing SH compiler: $SH_CC" >&2; exit 1; }
FL="-mb -m4a-nofpu -O2 -ffreestanding -nostdlib -fno-pic -fno-builtin -Wall"
for t in serial ubc btu usb sd nor fat norfl nand rtc cp; do
    extra=""; [ -f ${t}_asm.S ] && extra=${t}_asm.S
    [ $t = btu ] && extra="btu_real/btu.c btu_real/btu_entry.S btu_real/probes.c"
    [ $t = norfl ] && extra="nkshim/norflash.c"
    "$SH_CC" $FL -I. -Inkshim -o $t.elf crt0.S exw_libc.c $t.c $extra -T ld.ld -static -nostartfiles -Wl,-EB -lgcc
    echo "built $t.elf"
done
