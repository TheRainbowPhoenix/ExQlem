# Standalone DSP core and optional QEMU TCG plugin.
CC ?= cc
OPTFLAGS ?= -O3
CFLAGS += -std=c11 -Wall -Wextra -Werror
QEMU_INCLUDE ?= ../../include/qemu
GLIB_CFLAGS = $(shell pkg-config --cflags glib-2.0)
GLIB_LIBS = $(shell pkg-config --libs glib-2.0)
PYTHON ?= python3
CLANG_FORMAT ?= clang-format-18
C_SOURCES = native_core.c native_core.h spu_dma.c spu_dma.h spu_plugin.c tools/spu_run.c tests/bench_core.c

.PHONY: all core check clean format format-check
all: core spu_plugin.so
core: native_core.so spu-run

native_core.so: native_core.c native_core.h spu_dma.c spu_dma.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OPTFLAGS) -fPIC -shared native_core.c spu_dma.c -o $@

spu_plugin.so: spu_plugin.c native_core.c native_core.h spu_dma.c spu_dma.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OPTFLAGS) -fPIC -shared -I$(QEMU_INCLUDE) $(GLIB_CFLAGS) spu_plugin.c native_core.c spu_dma.c -o $@ -pthread $(GLIB_LIBS)

spu-run: tools/spu_run.c native_core.c native_core.h spu_dma.c spu_dma.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OPTFLAGS) -I. tools/spu_run.c native_core.c spu_dma.c -o $@

bench-core: tests/bench_core.c native_core.c native_core.h spu_dma.c spu_dma.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OPTFLAGS) -I. tests/bench_core.c native_core.c spu_dma.c -o $@

check: core
	mkdir -p build/test-results
	$(PYTHON) tests/test_native_timing.py --out build/test-results/timing.json
	$(PYTHON) tests/test_audio_control.py --out build/test-results/audio-control.json
	$(PYTHON) tests/test_fsi_register_irq.py --out build/test-results/fsi-register-irq.json
	$(PYTHON) tests/test_dma.py --out build/test-results/dma.json
	set -e; for mode in alu mac move mixed; do \
	    $(PYTHON) tests/test_native_diff.py --mode $$mode --cases 3000 --out build/test-results/$$mode.json; \
	done
	$(PYTHON) -c 'import json,pathlib; reports=[json.loads(pathlib.Path("build/test-results", m+".json").read_text()) for m in ("alu","mac","move","mixed")]; assert all(r["passed"]==r["cases"] and not r["skipped"] and not r["failed"] for r in reports), reports'

format:
	$(CLANG_FORMAT) -i $(C_SOURCES)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(C_SOURCES)

clean:
	rm -f spu_plugin.so native_core.so spu-run bench-core
	rm -rf build
