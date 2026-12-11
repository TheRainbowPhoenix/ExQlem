# Exword native FSI audio (experimental)

The DSP produces PCM; the FSI FIFO consumes complete frames at its configured
rational sample clock. An ExQlem-specific plugin API transfers each consumed
FSI-A stereo frame to the Exword board's bounded native audio queue. The QEMU
audio callback drains that queue via AUD_write. No SCIF, host oscillator, or
Python audio processing is involved. The core retains all 24 sample bits
when converting to signed 32-bit QEMU voice samples.

Example, with the matched QEMU/plugin build and a ROM-derived DSP guest:
```sh
SPU_FSI_NATIVE=1 SPU_FSI_CHANNELS=2 SPU_FSI_RATE=16000 \
SPU_FSI_CLOCK_HZ=117964800 SPU_FSI_IRQ_VECTOR=1 SPU_MAILBOX_IRQ=1 \
SPU_START_MODE=vector qemu-system-sh4eb \
  -M exword,fsi-audiodev=fsi,fsi-sample-rate=16000 \
  -audiodev wav,id=fsi,path=out.wav,out.frequency=16000,out.channels=2,out.format=s16 \
  -plugin /path/to/spu_plugin.so -kernel guest.elf
```
For a speaker select a supported native backend instead of wav (see
`-audiodev help`). The plugin logs accepted/rejected native frames. The board
queue is bounded; a rejected frame is not silently reported as delivered.

Register mode is enabled automatically for native audio, or explicitly via
SPU_FSI_REGISTER_IRQ=1 for standalone capture. FSI INT_ST is a separate
write-zero-to-clear status register and IEMSK/IMSK are independent enables.
TX A/B use bits 0/8. The live hardware dump showed TX status 0x204b00,
both masks 1, and 128-frame stereo capacity in the stock descriptor.
The nonempty status bit 21 is modeled in register mode; the complete upper
FIFO status truth table and exact threshold/clock selection are still
provisional. Legacy synthetic IRQ mode remains for existing tests.

Limitations: the controller is still a plugin, with SH4 TB-count scheduling;
the native audio sink does not make that silicon-accurate or wall-clock
synchronized. Interrupt entry is still IDLE-only. Native output is FSI-A
stereo, Exword only, explicit rate. Full SH4 register sharing, real bank
partitioning, DMA, codec mute/power control, and ROM boot are separate work.
