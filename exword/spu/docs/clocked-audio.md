# Clocked SPU audio experiment

Pure C runtime. The ROM is supplied locally, not distributed here.

```
make QEMU_INCLUDE=/path/to/qemu/include/qemu
python tools/extract_exword_spu.py /path/to/ROM32A.BIN /tmp/stock
python tests/test_clocked.py /tmp/stock --out /tmp/clocked --fixture /tmp/fixture
python tests/test_stock_mailbox.py /tmp/stock /path/to/ROM32A.BIN --out /tmp/mailbox.json
python tests/test_stock_eq.py /tmp/stock --out /tmp/eq.json
```

The stock transfer subroutine 0x12cb is unmodified. The clocked test adds a
small PRAM IRQ wrapper, stages a ring buffer and enables the clock after
prefill. It is not the stock scheduler. The C FIFO retains actual 24-bit
payloads, drains whole frames on rational clock deadlines and generates
threshold interrupts. FSI_DAC effects include channel and underrun marker.
The configured FSI clock rate is not yet derived from hardware CPG/FSI
registers. FSI base, FIFO IRQ bit/vector and threshold are test settings.
The ROM mailbox route IESETD bit16 -> vector3 is separately exercised on
unmodified stock code. IRQ delivery is restricted to IDLE, not general
preemption. The route and gain commands, resampling configuration,
profile selection, preset upload and apply/reset commands were tested.
ROM default route disables preset filters, and firmware correctly returns
-2. Test enabling them gives success and all 25 coefficients stored in
reversed per-row order. The preset filter at 0x27e7 independently passes
identity and two-tap tests. Full resampling, parametric coefficient generation,
DSP DMA, and continuous stock scheduler are not completed. Buffer submission
0x10008 reaches DMA setup, then waits for completion.

Example integration (use a USB-ready PythonExtra guest, with the supplied
tools/hello.py generic loader; no Python in the plugin):

```
SPU_FSI_A_DAC=/tmp/dac.raw SPU_FSI_CHANNELS=2 \
SPU_FSI_CAPTURE_FRAMES=8000 SPU_FSI_CLOCK_HZ=117964800 \
python tools/run_program.py --qemu /path/to/qemu-system-sh4eb \
  --kernel /path/to/usb-ready.elf --manifest /tmp/fixture/manifest.json \
  --preload --out /tmp/qemu-test --timeout 90
```

For this command, check actual SPU frequency in QEMU log and set FSI clock
accordingly. Set manifest `capture` to `[{ "file": "/tmp/dac.raw", "bytes": 48000 }]`
to wait for the full capture. QEMU clocks still driven by estimated SH4
instruction count. The successful earlier run used SPU grant clock 117964800
and FSI model 29491200 (4x mismatch), so proves payload sequence, not full-system
sample timing. It captured first 8000 frames without loss; three extra silent
frames after EOF were not written to the capped capture. A matched-clock
retry timed out at 2505 consumed frames (no overflow or underrun); this partial
run is retained. The capture limit now limits the output file, not the clock.
The standalone three-quantum tests verify exact model timestamps and 0 underrun.
No host speaker integration, no hardware timing claim, no native QEMU device.
