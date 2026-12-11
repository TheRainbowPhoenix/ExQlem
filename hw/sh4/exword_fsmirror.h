/*
 * EX-word host filesystem mirror
 *
 * Serves the firmware's \\drv0 and \\data0 volumes from host directories, so
 * the stock ROM can run without a NAND dump.  See exword/docs/fsmirror.md.
 *
 * Copyright (c) 2026 ExQlem contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SH4_EXWORD_FSMIRROR_H
#define HW_SH4_EXWORD_FSMIRROR_H

#include "qemu/osdep.h"
#include "system/memory.h"

/*
 * Patch the file API of an XD-A8500 ROM image (already loaded in @rom) so
 * that calls on \\drv0 and \\data0 are answered from @dir.  Writes go to
 * @overlay (copy-on-write; @dir is never modified).  Calls on any other
 * volume (\\sys0, \\crd0) run the original ROM code.  Returns false and sets
 * @errp if the ROM is not the build the hook table was written for.
 */
bool exw_fsmirror_install(MemoryRegion *sysmem, uint8_t *rom, size_t rom_len, const char *dir,
                          const char *overlay, Error **errp);

#endif
