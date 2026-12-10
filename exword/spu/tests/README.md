# Regression tests

Run from the SPU directory. `make check` is ROM-free and fails on skipped
differential cases. Python reference code under this directory is not imported
by the runtime. No proprietary fixtures are included.

## Stock ROM (optional)

```sh
mkdir -p build/stock-results
python tools/extract_exword_spu.py /path/to/ROM32A.BIN build/stock
python tests/test_stock.py build/stock --out build/stock-results/stock.json
python tests/test_stock_extra.py build/stock --out build/stock-results/extra.json
python tests/test_stock_extra.py build/stock --core 1 --out build/stock-results/extra-dsp1.json
python tests/test_stock_audio.py build/stock --out build/stock-results/audio
python tests/test_clocked.py build/stock --out build/stock-results/clocked
python tests/test_stock_eq.py build/stock --out build/stock-results/eq.json
python tests/test_stock_mailbox.py build/stock /path/to/ROM32A.BIN --out build/stock-results/mailbox.json
```

The optional `--baseline` argument for test_stock_extra accepts a separately
built historical runner; no duplicate source is tracked.

## Full-system tests (optional)

Prepare a bootable native-test ELF with PythonExtra and tools/hello.py, or
an original HH3 packed by pythonextra-nativetest. Pass external paths
explicitly. Set `PYTHONPATH=$PWD/tools` for the integration helpers.

```sh
export PYTHONPATH=$PWD/tools
python tests/run_xy.py --qemu /path/to/qemu-system-sh4eb --kernel /path/to/template.elf --out build/xy --plugin
python tests/run_rend400.py --qemu /path/to/qemu-system-sh4eb --plugin /path/to/spu_plugin.so --kernel /path/to/usb-ready.elf --spu-tools /path/to/spu-tools --out build/render
# The recorded --seed reproduces the chosen color and completion flag.
# Use upstream mergmann/spu-tools at 2acb657a3c449c6bca7ebd49d4ebc15814bbc69e.
python tests/hh3_smoke.py --kind comm --qemu /path/to/qemu-system-sh4eb --kernel /path/to/spucomm.elf --out build/hh3
```

The `run_xy.py` flags `--dual`, `--bus`, `--memset` and `--gradient 528`
select related integration cases. memset.hex is the assembled reference
program, with its source and MIT license retained. The generic uploader is
`tools/run_program.py`; it takes a JSON manifest of raw memory writes and
readback, without any workload-specific DSP logic. Use the bare-metal OS
repository's mirror_fls0.py for writable SPUtr exports. To test the actual
saved file, generate the input with `python tests/hh3_smoke.py --fixture-root
/path/to/root`, pack SPUtr with that root and `--writable`, then run the HH3
smoke test with `--kind tr --mirror-tool /path/to/pythonextra-nativetest/tools/mirror_fls0.py`.
Without --mirror-tool the HH3 test checks execution only.

## Benchmarking

`make bench-core` builds the workload-independent C benchmark executable.
It accepts PRAM, XRAM, YRAM, PC, repeats, budget and optional REG:VALUE pairs.
Use `make_rend_fixture.py` or `prepare_bench_stock.py` to create inputs.
Compare historical builds by checking out the old commit in a separate
worktree. No bundled baseline implementation is necessary.
