# Experimental SPU2 reference backend
Linux opt-in TCG plugin. This is not a native QEMU device and is not enabled by default.
Build with make -C exword/spu (Python development headers and GLib development
package required). Load with:
```
qemu-system-sh4eb -M classpad,vram=0x0c000000 -kernel boot.elf \
  -plugin /absolute/path/exword/spu/spu_plugin.so,path=/absolute/path/exword/spu
```
The supplied silicon-derived isa.py and dsp_emu.py are the instruction reference.
The controller maintains two worker states and queues host-memory effects onto the
SH4 vCPU callback thread. The standard PBANKC/XBANKC profile, core reset, COM and
aligned SDRAM bus-through are modeled. Unsupported instructions stop the core.
The initial scheduling is SH4 translated-instruction-count based, not cycle-accurate;
the Python GIL limits parallelism. Host read gating, arbitrary bank remaps, IRQs,
migration, full DMA and precise bus latency are not implemented.
No Casio OS binaries, HH3 binaries or ROM contents are distributed here.

The original XYPRAM test is included. For serial SPUcomm.hh3, use the high-load
stub OS branch (pythonextra-nativetest feat/hh3-high-load-debug-abi). SPUcomm speaks
a different protocol from USB v5. It is not interchangeable with the USB host client.
