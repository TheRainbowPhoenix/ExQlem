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

## rend400 point-cloud regression

Use a local checkout of https://github.com/mergmann/spu-tools (assembler,
programs/rend400.spu, data/points.csv). The runner reproduces run_demo.py's
Q23 inputs, matrix, reciprocal table, and 1024-point padding; it changes
only USB transfer size (1024-byte chunks), completion polling and capture.
Do not stop after the original 0.5-second hardware wait on this slow
reference backend.

```sh
python3 exword/spu/run_rend400.py --qemu /path/to/qemu-system-sh4eb \
  --kernel /tmp/pythonextra.elf --spu-tools /path/to/spu-tools --out /tmp/rend400
ffmpeg -framerate 10 -pattern_type glob -i '/tmp/rend400/frame-*.ppm' \
  -vf scale=640:1056:flags=neighbor -c:v libx264 -pix_fmt yuv420p rend400.mp4
```
The original 82-word program (SHA256
6257d7e449870d64818be6a89dacb8913bec8ec31eb464872d6bff0347702351)
rendered 7958 source points padded to 8192 in four views, all done=42.
The local reference-backend logs show 475188 modeled cycles and 8192
bus-through writes each, zero unknowns. Video playback is accelerated.

## SPUtr writable output

Use the stub's feat/hh3-high-load-debug-abi branch (commit
7e398eb98645baef29fe09099d67dfdca57b101b), which supports --writable and
tools/mirror_fls0.py. Its CI run 48626985080 passed. Use this new fixture
instead of the earlier execution-only fixture:
```sh
python3 exword/spu/verify_spu_container.py --fixture-root /tmp/tr-root
# In pythonextra-nativetest:
python3 tools/pack.py --firmware build/firmware.elf --hh3 /local/SPUtr.hh3 \
    --root /tmp/tr-root --writable --out /tmp/tr.elf
# Add the optional matching local ROM font with --debug-font-rom if desired.
# Run ExQlem with the plugin and QMP socket; after SPUtr says output closed:
python3 tools/mirror_fls0.py --qmp /tmp/qmp.sock --root ./fls0
# Back in ExQlem:
python3 exword/spu/verify_spu_container.py --verify ./fls0/spu/out/smoke.container.bin
```
The unmodified SPUtr wrote a 44-byte result with XRAM and YRAM records,
SHA256 113fa62a8efd37e39a18e2e37297a60bbe280d71a51049220ffc09095822bdd8.
The stub overlay is not the physical Fugue/FAT16 flash format; export is
a validated snapshot after close, not continuous bidirectional mounting.
