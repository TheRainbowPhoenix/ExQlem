QEMU_INCLUDE ?= ../../include
PYTHON_CONFIG ?= python3-config
GLIB_CFLAGS := $(shell pkg-config --cflags glib-2.0)
GLIB_LIBS := $(shell pkg-config --libs glib-2.0)
.PHONY: all clean
all: spu_plugin.so
spu_plugin.so: spu_plugin.c
	$(CC) -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I$(QEMU_INCLUDE) $(GLIB_CFLAGS) $(shell $(PYTHON_CONFIG) --includes) $< -o $@ $(shell $(PYTHON_CONFIG) --embed --ldflags) $(GLIB_LIBS)
clean:
	rm -f spu_plugin.so
