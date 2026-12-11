/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_SH4_EXWORD_FSI_H
#define HW_SH4_EXWORD_FSI_H

#include "qapi/error.h"

typedef struct ExwordFsiAudio ExwordFsiAudio;

/* Temporary output bridge for the clocked SPU plugin. The plugin delivers
 * consumed FSI-A words, not the contents of the transmit FIFO at issue. */
ExwordFsiAudio *exword_fsi_audio_new(const char *id, unsigned rate,
                                    unsigned channels, Error **errp);
void exword_fsi_audio_reset(ExwordFsiAudio *s);
#endif
