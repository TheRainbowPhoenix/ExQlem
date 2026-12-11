/* SPDX-License-Identifier: GPL-2.0-or-later
 * Native QEMU audio sink for the Exword SPU2 FSI-A stream.
 *
 * The DSP plugin submits complete PCM frames from its vCPU callback. Only
 * QEMU's audio callback consumes them and calls AUD_write. No worker calls
 * the audio subsystem, and host output cadence cannot advance the DSP.
 */
#include "qemu/osdep.h"
#include "qemu/plugin.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/boards.h"
#include "audio/audio.h"

#define FSI_AUDIO_QUEUE_FRAMES 32768

typedef struct {
    QEMUSoundCard card;
    SWVoiceOut *voice;
    GMutex lock;
    unsigned channels;
    size_t head;
    size_t queued;
    int16_t pcm[FSI_AUDIO_QUEUE_FRAMES * 2];
} FsiAudioSink;

static FsiAudioSink sink;

/* Runs on the QEMU audio/main-loop side, not on a DSP worker. */
static void fsi_audio_output(void *opaque, int available)
{
    FsiAudioSink *s = opaque;
    size_t frame_bytes = s->channels * sizeof(int16_t);
    size_t free_frames = available > 0 ? (size_t)available / frame_bytes : 0;

    g_mutex_lock(&s->lock);
    while (s->queued && free_frames) {
        size_t count = MIN(s->queued, free_frames);
        count = MIN(count, FSI_AUDIO_QUEUE_FRAMES - s->head);
        size_t bytes = AUD_write(s->voice, s->pcm + s->head * s->channels, count * frame_bytes);
        size_t consumed = bytes / frame_bytes;
        s->head = (s->head + consumed) % FSI_AUDIO_QUEUE_FRAMES;
        s->queued -= consumed;
        free_frames -= consumed;
        if (consumed < count)
            break;
    }
    g_mutex_unlock(&s->lock);
}

bool qemu_plugin_exword_audio_open(const char *audiodev, unsigned rate, unsigned channels)
{
    Error *err = NULL;
    audsettings settings = {
        .freq = rate,
        .nchannels = channels,
        .fmt = AUDIO_FORMAT_S16,
        .endianness = AUDIO_HOST_ENDIANNESS,
    };

    if (!current_machine ||
        strcmp(object_get_typename(OBJECT(current_machine)), "exword-machine") || !audiodev ||
        !*audiodev || !rate || rate > 192000 || !channels || channels > 2 || sink.voice)
        return false;

    sink.card.state = audio_state_by_name(audiodev, &err);
    if (!sink.card.state) {
        error_report_err(err);
        return false;
    }
    if (!AUD_register_card("Exword FSI-A", &sink.card, &err)) {
        error_report_err(err);
        return false;
    }
    sink.channels = channels;
    sink.voice = AUD_open_out(&sink.card, NULL, "Exword FSI-A", &sink, fsi_audio_output, &settings);
    if (!sink.voice) {
        AUD_remove_card(&sink.card);
        error_report("Exword: failed to open FSI-A audio voice");
        return false;
    }
    AUD_set_active_out(sink.voice, 1);
    return true;
}

/* Called from the vCPU; the queue never waits for the host backend. */
size_t qemu_plugin_exword_audio_submit(const int16_t *pcm, size_t frames)
{
    if (!sink.voice || !pcm)
        return 0;

    g_mutex_lock(&sink.lock);
    size_t accepted = MIN(frames, FSI_AUDIO_QUEUE_FRAMES - sink.queued);
    size_t tail = (sink.head + sink.queued) % FSI_AUDIO_QUEUE_FRAMES;
    size_t first = MIN(accepted, FSI_AUDIO_QUEUE_FRAMES - tail);
    size_t frame_bytes = sink.channels * sizeof(int16_t);
    memcpy(sink.pcm + tail * sink.channels, pcm, first * frame_bytes);
    memcpy(sink.pcm, pcm + first * sink.channels, (accepted - first) * frame_bytes);
    sink.queued += accepted;
    g_mutex_unlock(&sink.lock);
    return accepted;
}

void qemu_plugin_exword_audio_reset(void)
{
    g_mutex_lock(&sink.lock);
    sink.head = sink.queued = 0;
    g_mutex_unlock(&sink.lock);
}
