# Native Exword FSI-A audio

The existing DSP plugin supplies clocked DAC frames to a bounded native QEMU
audio queue; the QEMU audio callback writes them through AUD_write. This is
not SCIF or a host oscillator. The sink accepts one or two channels and
converts the signed 24-bit sample to its high 16 bits for QEMU PCM16. Optional
raw DAC capture retains all 24 bits. Native audio is opt-in and is rejected
for ClassPad, which does not have a speaker on this board profile.

Use the QEMU and SPU plugin from the same package (ExQlem plugin API v6).
For example, with a guest that initializes and runs the DSP:

```sh
SPU_FSI_AUDIO=fsi SPU_START_MODE=vector \
  bin/qemu-system-sh4eb -M exword -kernel guest.elf \
  -plugin bin/spu_plugin.so \
  -audiodev wav,id=fsi,path=out.wav,out.frequency=16000,out.channels=2,out.format=s16
```

For host speakers, use an available QEMU audio driver (see
`-audiodev help`) instead of wav and retain id=fsi. Linux packages enable
ALSA (`-audiodev alsa,id=fsi`) and PulseAudio (`-audiodev pa,id=fsi`);
Windows packages enable DirectSound (`-audiodev dsound,id=fsi`). Set SPU_FSI_RATE and
SPU_FSI_CHANNELS to match the guest's configured output. Native audio defaults
to 16 kHz stereo, DSP1, FSI-A, vector 1, mailbox IRQ enabled, 256 sample words
in the FIFO, 32-frame threshold. The FSI rate and interrupt mapping remain
experimental and are not yet read from the board's FSI registers. Without a
SPU_FSI_CLOCK_HZ override, the DSP rate at start is inferred from the current
CPG clock model; subsequent frequency changes are not tracked by the FSI.

The queue retains at most 32768 complete frames. If full, the plugin records
dropped frames, rather than blocking a vCPU or changing the guest DSP clock.
A core reset discards queued frames. The controller still estimates elapsed
time from SH4 translation-block instruction counts, so it does not yet
guarantee real-time pacing with a physical sound device. The native audio
callback cannot advance the DSP or synthesize the waveform.

FSI threshold requests are now separate from IESETD mailbox requests. At each
sample deadline, a low FIFO may latch a request; it is consumed at successful
IDLE IRQ entry. The next sample deadline can rearm it. This avoids a persistent
mailbox latch causing an interrupt storm when the stock vector-1 handler does
not acknowledge IECLRD. True peripheral status/mask and asynchronous IRQ
entry remain to be implemented.

ROM-free packaged emulator regression:
```sh
python3 exword/spu/tests/test_fsi_output.py --qemu bin/qemu-system-sh4eb \
  --plugin bin/spu_plugin.so --out build/fsi-test
```

Optional original firmware test: extract DSP images from your own Exword ROM
with tools/extract_exword_spu.py, then pass `--stock /path/to/stock/dsp1
--pitch 39` (or 19) to the same test. It replays the original ROM mailbox
beep descriptor from an SH4 test ELF and checks the exact PCM against the
previous stock waveform reference. Neither the ROM nor DSP images are
committed.

SPU_FSI_AUDIO_FRAMES limits the native queue submissions only for diagnostic
captures. Normal speaker use leaves it unset. No Python code creates the WAV;
it is written by QEMU's native wav audio driver.

The Linux native WAV regression was also exercised with unmodified stock DSP1
firmware at pitch indices 19 and 39: 4000 stereo frames at 16 kHz, with
zero dropped frames and exact agreement between the PCM16 WAV payload and
the high 16 bits of the independently captured 24-bit DAC stream. Physical
speaker timing and the original full ROM boot are not yet validated.
