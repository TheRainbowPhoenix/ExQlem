/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "audio/audio.h"
#include "exword_fsi.h"

#define FSI_A_DODT 0xfe3c0024u
#define FSI_QUEUE_FRAMES 32768u

struct ExwordFsiAudio {
    MemoryRegion port;
    QEMUSoundCard card;
    SWVoiceOut *voice;
    unsigned channels;
    unsigned head, tail, queued;
    unsigned partial_count;
    int16_t partial[2];
    int16_t *samples;
    bool active;
    uint64_t accepted, submitted, dropped;
};

/* QEMU audio and MMIO callbacks run under the device's BQL ownership.
 * Do not advance the DSP or synthesize missing samples in this callback. */
static void fsi_audio_callback(void *opaque, int avail)
{
    ExwordFsiAudio *s = opaque;
    unsigned frame_bytes = s->channels * sizeof(int16_t);

    while (s->queued && avail >= (int)frame_bytes) {
        unsigned frames = MIN(s->queued, FSI_QUEUE_FRAMES - s->head);
        frames = MIN(frames, (unsigned)avail / frame_bytes);
        size_t written = AUD_write(s->voice, s->samples + s->head * s->channels,
                                   frames * frame_bytes);
        unsigned consumed = written / frame_bytes;
        if (!consumed) {
            break;
        }
        s->head = (s->head + consumed) % FSI_QUEUE_FRAMES;
        s->queued -= consumed;
        s->submitted += consumed;
        avail -= consumed * frame_bytes;
    }
    /* QEMU may still own buffered frames. Reset explicitly deactivates
     * the voice; an empty device queue is not an end-of-stream signal. */
}

static uint64_t fsi_dodt_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void fsi_dodt_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned size)
{
    ExwordFsiAudio *s = opaque;

    /* FSI DODT carries signed 24-bit PCM. QEMU receives the high 16 bits.
     * Preserve channel order and never enqueue a partial stereo frame. */
    s->partial[s->partial_count++] = (int16_t)((value & 0xffffffu) >> 8);
    if (s->partial_count != s->channels) {
        return;
    }
    s->partial_count = 0;
    if (s->queued == FSI_QUEUE_FRAMES) {
        if (!s->dropped++) {
            warn_report("exword: FSI speaker queue overflow");
        }
        return;
    }
    memcpy(s->samples + s->tail * s->channels, s->partial,
           s->channels * sizeof(int16_t));
    s->tail = (s->tail + 1) % FSI_QUEUE_FRAMES;
    s->queued++;
    s->accepted++;
    if (!s->active) {
        s->active = true;
        AUD_set_active_out(s->voice, 1);
    }
}

static const MemoryRegionOps fsi_dodt_ops = {
    .read = fsi_dodt_read,
    .write = fsi_dodt_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

ExwordFsiAudio *exword_fsi_audio_new(const char *id, unsigned rate,
                                    unsigned channels, Error **errp)
{
    ExwordFsiAudio *s;
    struct audsettings as = {
        .freq = rate,
        .nchannels = channels,
        .fmt = AUDIO_FORMAT_S16,
        .endianness = AUDIO_HOST_ENDIANNESS,
    };

    if (rate < 8000 || rate > 192000 || channels < 1 || channels > 2) {
        error_setg(errp, "invalid Exword FSI playback format");
        return NULL;
    }
    s = g_new0(ExwordFsiAudio, 1);
    s->channels = channels;
    s->card.state = audio_state_by_name(id, errp);
    if (!s->card.state || !AUD_register_card("Exword FSI-A", &s->card, errp)) {
        g_free(s);
        return NULL;
    }
    s->voice = AUD_open_out(&s->card, NULL, "fsi-a", s, fsi_audio_callback, &as);
    if (!s->voice) {
        error_setg(errp, "could not open Exword FSI-A audio voice");
        AUD_remove_card(&s->card);
        g_free(s);
        return NULL;
    }
    s->samples = g_new0(int16_t, FSI_QUEUE_FRAMES * channels);
    memory_region_init_io(&s->port, NULL, &fsi_dodt_ops, s, "exword.fsi-a-dac", 4);
    memory_region_add_subregion_overlap(get_system_memory(), FSI_A_DODT,
                                        &s->port, 5);
    return s;
}

void exword_fsi_audio_reset(ExwordFsiAudio *s)
{
    if (!s) {
        return;
    }
    AUD_set_active_out(s->voice, 0);
    s->active = false;
    s->head = s->tail = s->queued = s->partial_count = 0;
    s->accepted = s->submitted = s->dropped = 0;
}
