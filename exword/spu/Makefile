# Default portable build. Optional: OPTFLAGS="-O3 -march=native -flto".
# SIMD experiment: OPTFLAGS="-O3 -msse4.1 -DSPU_EXPERIMENT_SSE41" (x86-64 SSE4.1 only).
OPTFLAGS ?= -O3
QEMU_INCLUDE ?= ../../include
PYTHON_CONFIG ?= python3-config
GLIB_CFLAGS := $(shell pkg-config --cflags glib-2.0 2>/dev/null || echo -Icompat)
GLIB_LIBS := $(shell pkg-config --libs glib-2.0 2>/dev/null || echo -l:libglib-2.0.so.0)
.PHONY: all clean
all: spu_plugin.so native_core.so spu-run
native_core.so: native_core.c native_core.h
	$(CC) $(OPTFLAGS) -std=c11 -Wall -Wextra -Werror -fPIC -shared $< -o $@
spu_plugin.so: spu_plugin.c native_core.c native_core.h
	$(CC) -shared -fPIC $(OPTFLAGS) -std=c11 -Wall -Wextra -Werror -I$(QEMU_INCLUDE) $(GLIB_CFLAGS) spu_plugin.c native_core.c -o $@ -pthread $(GLIB_LIBS)
reference_plugin.so: spu_plugin_reference.c
	$(CC) -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I$(QEMU_INCLUDE) $(GLIB_CFLAGS) $(shell $(PYTHON_CONFIG) --includes) $< -o $@ $(shell $(PYTHON_CONFIG) --embed --ldflags) $(GLIB_LIBS)
clean:
	rm -f spu_plugin.so native_core.so reference_plugin.so spu-run bench-core
spu-run: spu_run.c native_core.c native_core.h
	$(CC) $(OPTFLAGS) -std=c11 -Wall -Wextra -Wno-misleading-indentation spu_run.c native_core.c -o $@

bench-core: bench_core.c native_core.c native_core.h
	$(CC) $(OPTFLAGS) -std=c11 -Wall -Wextra -Werror bench_core.c native_core.c -o $@
