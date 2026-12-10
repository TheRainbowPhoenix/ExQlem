# ExQlem SPU2 pure-C runtime + stock firmware validation

This update is a general instruction engine, not a graphics renderer or a host FFT.
Default runtime: `native_core.c/.h` + `spu_plugin.c` (QEMU TCG plugin, two pthread
workers). `spu_run.c` is a standalone native command-line machine-code runner.
Neither runtime links Python or dispatches on firmware signatures, routine names,
or program hashes. All decoded operations use the same ISA engine. Unimplemented
or explicitly rejected behavior remains a limitation. The existing Python reference
and ctypes adapter are offline differential-testing utilities; the optional
`reference_plugin.so` is a separate build, never a fallback for the default plugin.
The PythonExtra guest fixture is a USB memory transport; `run_program.py` is a
generic uploader/readback client. `run_rend400.py` and `make_rend_fixture.py` prepare
model/matrix/table input data and observe completion; no host vertex projection.

## Build/run

Copy backend files to exword/spu on the experimental SPU branch. Build against
ExQlem's actual plugin API header (tested QEMU 10.1.0, plugin API v5):

```
make QEMU_INCLUDE=../../include
SPU_START_MODE=vector qemu-system-sh4eb ... -plugin /absolute/path/spu_plugin.so
./spu-run --pram program.bin --xram xram32.bin --yram yram32.bin \
  --start vector --cycles 1000000 --out-x output.bin
```

PRAM = BE32 instruction words; X/Y files = BE32 cells in bits 31:8. `--start legacy`
starts at word zero; `--start vector` uses PRAM[0] low 16 bits (stock firmware).
Plugin default remains legacy to preserve older vectorless tests. Set vector for
stock firmware. Standalone default is vector. Optional raw SDRAM image, register
inputs (`--reg cell:value`), I/O seeds (`--io addr:value`), X/Y overrides, output
registers (`--out-regs`, 64 BE32 cells), and byte-exact SDRAM output. No display code.
CLI terminal stop=1 HALT, stop=2 IDLE, stop=3 error; budget exhausted is not completion.
Terminal HALT/IDLE fetch is not counted as an executed cycle in these reports.

## Stock test reproduction

Extract the previously supplied firmware-spu archive locally; use the C102 directory
containing dsp0 and dsp1, each with program.bin, xram32.bin, yram32.bin. New uploads
are not whole PRAM: upload 0 equals the first 13,312 bytes of DSP1 YRAM32;
upload 1 equals DSP0 YRAM32 (7,760 bytes) followed by 1,456 bytes of DSP1 PRAM.
No firmware images are distributed in this package.

```
python test_stock.py /path/to/C102-directory --out stock-results.json
python prepare_stock.py /path/to/C102-directory /tmp/stock-input
python run_program.py --preload --qemu /path/to/qemu-system-sh4eb \
  --kernel /path/to/PythonExtra-usb-server.elf \
  --manifest /tmp/stock-input/boot.json --out /tmp/stock-boot
# repeat with fft64.json and fft128.json, unique output directories
```

`--preload` uses QEMU's standard loader to stage raw data at the DSP apertures,
then USB restores first words clobbered by the guest's RAM sanity check and
sets the normal control registers. QMP readback verifies all input bytes before
release. The stub/host does NOT execute DSP code. Full stock boot input images
are unchanged; X[0] and X[1] are configured with 0xe000/0x3000 as inferred from
stock initialization disassembly, COM0=0x500000, SPUADR=0x0cf00000. Both firmware
images enter IDLE and answer COM0=0x600000. These are experimental host descriptors,
not asserted as the exact stock OS initialization sequence. FFT wrapper changes
reset vector and appends a short DSP CALL.D harness outside the stock code; actual
FFT body is untouched. Independent DFT/CRC/divmod used only for offline result checks.
Large stock bulk USB uploads and an attempted PEFS staging path timed out/stalled
before execution; reports retained. Preloading passed for all six stock images and
both FFT calls. Direct USB uploads pass the renderer, XYPRAM and other regressions.

## Verification

- Four original rend400 screenshots match reference RGB pixel hashes exactly.
  475188 modeled cycles (PC0 mode), 8192 BT writes, zero reported unknowns per view.
- Same standalone executable runs two rend400 PRAM variants, black vs blue with
  identical 5053 point locations, completion flags 42 vs 73, only 2 changed words.
  Vector mode executes 475186 modeled cycles (skips the initial vector jump).
- Stock FFT64/128: 3 inputs each, 6 grant sizes (1/2/7/64/1024/32768), 36 runs,
  identical complete XRAM hash, exponent, modeled cycle counts and fetch counts
  across grant sizes. Both constant-input FFT routines also ran in ExQlem; USB
  returned the actual real/imaginary buffers and scale exponent.
- Original CRC16-XMODEM routines at 19df/224a return folded checksum 0xf2 for
  `123456789` (full CRC=0x31c3); original division routine at 000b passes 5 inputs.
- XYPRAM 16/16, dual MAC/reset/clock 8/8, bus read/write widths 6/6, memset,
  full gradient, original SPUcomm and SPUtr output all passed with pure C plugin.
- Timing/parallel tests include old-operand capture, dual MAC+XY issue, two-cycle
  OPMOVE, long XY moves, vector entry, and 2/4/8-cycle BT completion delay.

## Timing and limitations

Core tracks instruction cycles, delayed branches, nested loops, pending MAC
products and shared accumulator port behavior. Dual-product and parallel moves
issue together; old operands read before register commits. OPMOVE spans 2 cycles;
its effects are atomic in the model (no independent half-slot interleaving).
BT completion delay is configurable with SPU_BUS_CYCLES (default 2, provisional).
The plugin clock grants are still derived from translated SH4 instruction counts,
not a cycle-accurate SH4/SPU time base. SPU effects are committed at vCPU callback
boundaries, per-core order retained, not an accurate shared-bus arbiter. Host
CPG clock changes are supported for the tested profile; other clocks uncalibrated.
IDLE is currently terminal for execution until reset, so real interrupt wake-up,
interrupt timing, scheduler services, DMA coherence, bank ownership/remaps and
memory contention are not yet modeled accurately. Stock MDCT/codecs not validated.
Arbitrary programs can be uploaded but not every possible instruction, I/O register,
RAM mapping or timing hazard is supported. Stock boot and FFT conformance is not
proof of cycle-accurate silicon. Native core remains the previous tested C decoder;
new runtime removes Python controller and adds stock SPUADR host-bit conversion.
This is an experimental TCG plugin, not a production native QEMU device yet.

## Evidence and repository status

The included JSON/logs are from actual standalone and ExQlem runs. Input/output
hashes, stock test results, link dependencies, and screenshots are retained.
No stock firmware, combined ELF, ROM dump or proprietary HH3 included. The new
source is local and tested; direct git access failed DNS, so not pushed this run.

# Hot-path optimization update

The default runtime is still pure C, no Python execution or render/FFT hooks.
Private decoded PRAM entries are 36 instead of 132 bytes; the external
Move/Insn ABI is unchanged. Register normalization uses masks and sign bits,
only populated write slots are initialized/committed, accumulator results
use direct known-width splits, no-op moves and empty loop machinery are
skipped, and an identity accumulator-port remap avoids copying 12 cells.
The QEMU callback reuses its separate 4-byte write buffer instead of allocating
one GByteArray per write. DSP scheduling, cycle grants and bus delay remain
unchanged. No application-specific opcodes or special-function host code.

Portable GCC -O3 is the default. `OPTFLAGS="-O3 -march=native -flto"` can
be used for a local host build. `OPTFLAGS="-O3 -msse4.1 -DSPU_EXPERIMENT_SSE41"`
is an opt-in x86 SSE4.1 experiment for D8 dual products only. Do not distribute
that build to unsupported CPUs. It preserves the exact signed 24x24->49
products and shared-port rules but showed no reliable general speedup.
The portable library and plugin in this package were tested; the SIMD
variant additionally passed 12,000 differential cases and timing checks.

## Reproduce the benchmark (GCC, x86 SSE4.1)

```sh
make clean
make QEMU_INCLUDE=/path/to/exported/qemu/include all bench-core
python make_rend_fixture.py /local/spu-tools /tmp/render-fixture
python prepare_bench_stock.py /local/stock-set /tmp/stock-fixture
./bench_build.sh /tmp/spu-bench /tmp/render-fixture /tmp/stock-fixture
python bench_compare.py --bin-dir /tmp/spu-bench --render-fixture /tmp/render-fixture \
    --stock-fixture /tmp/stock-fixture --out benchmark.json
python test_stock_extra.py /local/stock-set --baseline /tmp/spu-bench/baseline-run \
    --out stock-extra.json
python test_stock_extra.py /local/stock-set --core 1 --baseline /tmp/spu-bench/baseline-run \
    --out stock-extra-dsp1.json
```

The baseline source is the immediately preceding pure-C engine, not Python.
The benchmark times single-process CPU time (not guest time) for execution,
ordered-effect hashing and generic SDRAM effect application, with setup and
final hashing excluded. Three randomized rounds; each round uses 15 render
runs or 60 transform runs after warmup. Results are medians of round medians.
GCC 14.2.0, Intel Xeon Platinum 8370C. PGO applies only to the standalone
benchmark build and was trained on renderer and FFT128; MDCT512 is held out.
No PGO QEMU plugin performance claim. Full-system final regression uses the
portable default, not the experimental PGO build. The tests validate matching
state and effect signatures, not actual ClassPad cycle accuracy.

Stock extra tests use the stock subroutines plus an appended HALT sentinel at
0x4000. Copy/fill are checked in both DSP images, including 2048-cell chunk
boundaries. Bitstream test checks 32 MSB-first bits and EOF -104. MDCT/IMDCT
compare against independent sine-windowed reference transforms, with returned
block floating-point exponent; random, tone, impulse and zero inputs. All
runs also compare final X/Y memory and register hashes and modeled cycle/fetch
counts to the baseline at four grant sizes. These are isolated function ABI
tests, not full audio codec/interrupt/DMA conformance.

The final renderer retry uses 512-byte uploads after the first 1024-byte
USB transfer timed out before execution. This is a known transport issue,
not an instruction failure. Final four QEMU screen captures match the old
pure-C outputs pixel for pixel; original and derivative standalone tests
match old results. Stock boot, FFT, CRC and division tests reran successfully.

# Audio / stock control-flow update

The new runtime remains pure C. No renderer, audio codec, FFT or oscillator is
implemented in the host interpreter. The FSI experimental peripheral accepts
24-bit words from guest IO stores, tracks occupancy/errors and exposes ordered
`SPU_FSI_TX` effects. A/B transmit capture is opt-in. The original stock DSP1
`s11_open` routine (PRAM 0x1183) constructs descriptors with these DSP-local IO
offsets:

| Port | direction | control | status | data |
|---|---|---|---|---|
| A | TX | 0x01 | 0x02 | 0x09 |
| A | RX | 0x04 | 0x05 | 0x08 |
| B | TX | 0x11 | 0x12 | 0x19 |
| B | RX | 0x14 | 0x15 | 0x18 |

Only TX is modeled. These offsets are **not** SH4 MMIO addresses. `SPU_FSI_BASE`
can relocate this experimental mapping; the default 0 matches the firmware's
local offsets. The stock `fsi_fifo_room` / `fsi_copy` routines (0x12ba/0x12cb)
show why occupancy must be reported in frames, not individual channel words.
The model capacity and drain period use words, while ST[16:8] uses frames.
The provisional flag mapping is UF bit 0 and OF bit 4. A one-cycle drain
period is an intentionally unpaced test, not the physical sample clock.
Capture occurs at **accepted TX writes**, not at the DAC or drain boundary.
The model tracks occupancy but does not yet retain a physical FIFO's payload
for DAC consumption; reset may discard queued words after they were captured.
The capture files preserve write order within a port. FSI data input, physical
serial format/clock, DMA, peripheral IRQ routing and native Exword audio sink
are not implemented. Both cores can still run independent native worker threads.

## Reproduction

Use original extracted stock images (`dsp0` and `dsp1` subdirectories containing
`program.bin`, `xram32.bin`, `yram32.bin`). Do not distribute proprietary
firmware. A test wrapper is appended outside stock code; only the reset vector
is changed for the full-system audio fixture. Python prepares input and verifies
outputs, with all subroutines executed by the C engine.

```sh
make QEMU_INCLUDE=/path/to/qemu/include
python3 test_stock_audio.py /path/to/stock-set --out evidence/audio --fixture /tmp/audio-fixture
python3 test_audio_control.py --out evidence/control.json
SPU_FSI_A_RAW="$PWD/evidence/qemu-fsi.raw" SPU_FSI_CHANNELS=2 \
SPU_FSI_CAPACITY=256 SPU_FSI_PERIOD=1 \
python3 run_program.py --qemu /path/to/qemu-system-sh4eb \
  --kernel /path/to/usb-ready-pythonextra.elf --manifest /tmp/audio-fixture/manifest.json \
  --out evidence/qemu-audio --preload
cmp evidence/qemu-fsi.raw evidence/audio/stock-fsi.raw
ffmpeg -f s24be -ar 8000 -ac 2 -i evidence/qemu-fsi.raw evidence/qemu-fsi.wav
```

The `--preload` option verifies raw PRAM/XRAM/YRAM bytes through QMP prior to
USB release; the known bulk-USB timeout is avoided. `run_program.py` accepts
arbitrary images, not just this fixture. For a test with no uploaded PCM, run
our 20-word original `audio_square.bin` (source `audio_square.spu`):

```sh
./spu-run --pram audio_square.bin --start vector --cycles 200000 \
  --fsi-a square.raw --fsi-period 1 --fsi-channels 2
ffmpeg -f s24be -ar 8000 -ac 2 -i square.raw square.wav
```

This produces 8,000 stereo frames entirely through guest stores, and the
sample pattern is checked independently. The 8 kHz WAV rate is a playback
choice; this is not proof of hardware-accurate frequency or real-time playback.
The standalone C runner also accepts `--fsi-b`, `--fsi-capacity`, `--fsi-base`.
The plugin supports `SPU_FSI_B_RAW`, `SPU_FSI_CORE` (default 1), `SPU_FSI_BASE`,
`SPU_FSI_CHANNELS`, `SPU_FSI_CAPACITY` (words, <=511), `SPU_FSI_PERIOD` (cycles
per word; 0 means no automatic drain). Capacity must divide evenly by channels.

## ISA/control changes

* TRAP operand is the next fetched word, not necessarily PC+1: verified in a
  taken branch delay slot. Its operand is consumed, not executed; saved PC and
  flags match the test. This follows the supplied spudis S51 finding.
* `spu_irq_wake(core, vector)` enters vector 1..7 from actual IDLE/IDLETO only
  when IE is enabled and no pending pipeline/branch/bus/loop state remains.
  Both stock cores return from injected vectors 1..4 to their original IDLE
  location, with restored stack and flags. This is a standalone entry API,
  not asynchronous QEMU interrupt delivery. SWI/RTI and IDLETO return tested.
* Optional major-opcode issue counters (`spu_trace_opcodes`, `spu_opcode_count`)
  record the exercised major bytes, not a proof of all subopcode encodings.

## Validated audio routines

DSP0 0x2451 overlap-add, 0x245d history clear. DSP1 0x1183 port open, 0x12ba
FIFO room (inside 0x12cb transfer), 0x12cb circular-buffer transfer, 0x29eb
stereo gain and ramp. Audio routing in original DSP1 `out_task` 0x1ede also
references 0x2510 resampling, 0x28e8 circular FIR, 0x27e7 presets and 0x2635
EQ chain; these were identified in disassembly, not numerically tested here.
The entire stock command dispatcher, audio codecs and DMA have not yet been
validated end-to-end. Earlier FFT/MDCT/IMDCT, memory and bitstream tests are
in the existing suite. This update reran 12,000 differential cases, existing
timing tests and all four renderer views (pixel-identical). It did not rerun
all HH3/USB/bus/gradient integration tests in this turn.

The actual test results live in `evidence/`. The first QEMU audio attempt
used a file-selector fixture without the USB-ready script and timed out during
enumeration; the USB-ready fixture succeeded. The unpaced stock capture has
30,435 empty consumer opportunities (underruns), zero overflow, and exact
16,000 accepted/drained words. The custom square-wave capture has 3,605
underruns under the same intentionally aggressive consumer model. Neither is
an underrun-free real-time audio stream. The new source is tested locally;
not pushed to GitHub in this turn.
