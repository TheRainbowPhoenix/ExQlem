#!/bin/sh
# GCC benchmark variants. x86 host with SSE4.1 required for optional SIMD comparison.
set -eu
if [ "$#" -ne 3 ]; then echo 'usage: bench_build.sh BUILD_DIR RENDER_FIXTURE STOCK_FIXTURE' >&2; exit 1; fi
mkdir -p "$1"; B=$(realpath "$1"); R=$(realpath "$2"); S=$(realpath "$3"); cd "$(dirname "$0")"
CC=${CC:-gcc}
$CC -O3 -I. bench_core.c baseline/native_core.c -o "$B/baseline"
$CC -O3 -I. spu_run.c baseline/native_core.c -o "$B/baseline-run"
$CC -O3 -I. bench_core.c native_core.c -o "$B/final"
$CC -O3 -msse4.1 -I. bench_core.c native_core.c -o "$B/final-sse41"
$CC -O3 -msse4.1 -DSPU_EXPERIMENT_SSE41 -I. bench_core.c native_core.c -o "$B/final-simd"
$CC -O3 -march=native -flto -I. bench_core.c native_core.c -o "$B/final-native"
rm -rf "$B/pgo-final-data"
$CC -O3 -fprofile-generate="$B/pgo-final-data" -I. bench_core.c native_core.c -o "$B/final-pgo"
"$B/final-pgo" "$R/original.bin" "$R/x.bin" "$R/y.bin" 0 5 600000 >/dev/null
"$B/final-pgo" "$S/stock.bin" "$S/fft.bin" "$S/y.bin" 0x23d0 30 100000 8:0x8000 9:0x8100 47:0x80 48:0x4000 50:0x800 >/dev/null
$CC -O3 -fprofile-use="$B/pgo-final-data" -fprofile-correction -I. bench_core.c native_core.c -o "$B/final-pgo"
