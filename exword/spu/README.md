# SPU2 execution backend

General-purpose, pure-C ClassPad/Exword DSP instruction engine. It executes arbitrary
uploaded PRAM, not specific renderer or codec routines. The optional QEMU TCG
plugin uses two native workers and mirrors memory effects on the SH4 callback.
Python is only used by test and upload utilities.

## Layout

- `native_core.c/.h`: instruction decode, execution, registers, pipeline, memory
  and experimental peripherals (FSI FIFO, interrupts and bus-through).
- `spu_plugin.c`: optional QEMU integration. Not yet a native sysbus device.
- `tools/`: standalone C command-line runner, generic USB uploader and guest
  transport, QMP helper, local ROM extraction and SPUtr container verifier.
- `tests/`: differential oracle, instruction/pipeline tests, stock firmware
  routines, optional full-system integration tests and benchmark inputs.

## Integrated ExQlem build

The normal QEMU Meson build compiles and installs the plugin, standalone core
library and spu-run with the same cached compiler on Linux and Windows when
plugins are enabled. Pass `--enable-plugins` to configure. The packages contain
`bin/spu_plugin.so` or `bin/spu_plugin.dll`, respectively. Enable execution with
`-plugin <absolute-path-to-plugin>`; the plugin is still opt-in. The WASM target
needs a native device integration instead of a dynamically loaded plugin.

The existing build.yml tests the packaged native library, then runs the pinned
rend400 fixture through PythonExtra USB on both native platforms. Every run
chooses a new nonzero immediate color and completion flag and checks the exact
point mask. No ROM dumps are needed for these CI tests.

## Build and validate

On Linux install a C compiler, make, pkg-config, GLib development headers
(for the plugin), Python 3 (tests only) and clang-format-18.

```sh
make core            # native_core.so and spu-run; no QEMU or Python runtime
make                 # additionally compile spu_plugin.so against include/qemu
make check           # decoder sweep, timing, audio-control and 12k differential tests
make format-check    # reproducible C formatting
```

For an installed QEMU SDK use `make QEMU_INCLUDE=/path/to/include`.
The plugin requires the ExQlem QEMU plugin v5 memory-access interface.
`OPTFLAGS="-O3 -march=native -flto"` is optional, not the portable default.

Standalone execution:
```sh
./spu-run --pram program.bin --xram xram32.bin --yram yram32.bin \
    --start vector --cycles 1000000 --out-x result.bin
```

Plugin: pass `-plugin /absolute/path/spu_plugin.so` to qemu-system-sh4eb.
`SPU_START_MODE=legacy` starts PC zero; `vector` uses the PRAM reset entry.
See [native FSI audio](docs/native-fsi-audio.md) for the Exword audio backend.
See [runtime invariants](docs/runtime.md) for the execution and concurrency
model. See [clocked audio notes](docs/clocked-audio.md) for experimental audio and IRQ
configuration, and [tests](tests/README.md) for reproduction. The supplied ROM,
HH3 files and generated results are not tracked.

The current model uses estimated SH4 instruction-count scheduling rather
than QEMU virtual-time scheduling. Bus latency, IRQ routing and FSI clocks
remain provisional; stock streaming DMA, asynchronous preemption and native
speaker output are not complete. A passing test is not a silicon timing claim.

Old Python controller/plugin, baseline C snapshot, one-off probes, and
duplicate bare-metal OS pack/export helpers were removed from the active tree;
they remain accessible in Git history. Use pythonextra-nativetest for the
HH3 packer and writable fls0 exporter.
