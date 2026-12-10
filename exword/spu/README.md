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

## Original HH3 smoke tests (Linux)

Build the firmware from pythonextra-nativetest branch feat/hh3-high-load-debug-abi
(commit 0a1bc6e15aadc127ffdd2274c30d10297a3eb103). Its existing PythonExtra CI
passed in run 48620565493. Use local HH3s and, optionally, the matching local
7002 ROM via pack.py --debug-font-rom; never commit the ROM or HH3s.

```sh
python3 exword/spu/hh3_smoke.py --fixture-root /tmp/tr-root
# Pack SPUtr using the stub's tools/pack.py, --root /tmp/tr-root.
# Pack SPUcomm independently using the same firmware.
python3 exword/spu/hh3_smoke.py --kind comm --qemu /path/to/qemu-system-sh4eb --kernel /tmp/comm.elf --out /tmp/comm-test
python3 exword/spu/hh3_smoke.py --kind tr --qemu /path/to/qemu-system-sh4eb --kernel /tmp/tr.elf --out /tmp/tr-test
```

The smoke program writes X[0x10]=42, Y[0x10]=-1, COM7=77 and halts.
Both SPUcomm cores passed via serial; SPUtr passed via its original type-1
SPU2CTNR file loader on DSP0. SPUtr's result export currently fails with the
stub's read-only filesystem; the smoke test verifies DSP execution, not export.
See the PPM screenshots, JSON and plugin logs produced by the runner.

## PythonExtra USB XYPRAM regression

Pack PythonExtra with a fixture root containing only this directory's hello.py.
Then run run_xy.py --qemu /path/to/qemu-system-sh4eb --kernel /tmp/pythonextra.elf
--out /tmp/xy-test. The USB adapter is intentionally loopback-only and pairs with
the guest server subset here; it does not replace the real-device usbcomm.py.
This debug server provides raw memory and Python execution: never expose it
to untrusted clients. Prior local test of this flow passed all 16 XYPRAM cases.
The packaging/runner should be checked against the exact PythonExtra version
being used. Both runners require the Linux plugin built for the host Python ABI.
