# Native Exword audio: completion checklist

The SPU2 is a generic C instruction interpreter. The Linux/Windows builds
ship the optional TCG plugin, not an always-on QEMU device. No Python
interpreter is used in the runtime. Do not equate stock routine execution
or raw transmit capture with correct speaker playback.

## Verified baseline

- Arbitrary PRAM, XRAM and YRAM uploads through the PythonExtra USB server;
  the ROM-free CI test assembles the pinned upstream rend400 twice, varying
  its color and completion flag and checking every framebuffer pixel.
- Dual DSP workers, modeled MAC landing, parallel X/Y moves, hardware
  loops, delayed branches, bus-through, reset vector and IDLE IRQ entry.
- Original Exword firmware initialization, mailbox and preset/filter tests.
- FSI payload retention, rational frame clock and DAC capture, FIFO
  threshold IRQ refill through a small DSP-side wrapper. The one-second
  8 kHz stereo test has matching payload/timestamps across grant sizes.
- Stock transform and volume routines tested separately; stock coefficient
  installation and simple filter impulse response are tested. Proprietary
  ROM images are supplied locally, never committed to this repository.

## Before calling the speaker path complete

1. **Native QEMU peripheral:** move the controller from plugin callbacks
   into a QEMU device with MemoryRegion mappings, virtual-clock timers,
   reset, pause/resume, and deterministic worker synchronization. Expose
   FSI configuration and SPU/SH4 bank ownership rather than environment
   variables. Account for physical clocks, module gates and divider changes.
2. **DSP DMA:** validate direct and inter-DSP channels, packed 16/24-bit
   formats, fixed and circular address modes, bus arbitration, completion
   events, SH4/DSP visibility, and reset/abort. The local experimental
   direct-DMA prototype transfers real words and reaches the stock scheduler;
   it is not part of this stable merge and its timing/packed modes are not
   validated against hardware. Do not fake completion.
3. **Interrupts:** implement pending/mask/ack semantics and interrupt
   priorities for FSI, DMA, COM and other peripherals on both cores,
   including asynchronous preemption of running cores. Verify stack,
   flags, in-flight MAC/branch/loop behavior and lost-event cases.
4. **Stock playback:** boot both unmodified PRAM images, drive the ROM
   mailbox protocol, submit and reclaim successive SDRAM buffers, and
   let the stock scheduler refill FSI without guest IRQ wrappers.
   Verify independent PCM reference, timestamps, channel layout,
   under/overflows, stop/drain/restart, long streams and rate changes.
5. **DSP processing:** validate full polyphase FIR coefficient addressing
   and phase/history state at multiple input/output ratios; validate
   parametric EQ coefficient generation, gain changes and saturation.
   Existing FFT, MDCT/IMDCT, gain and fixed-coefficient filter tests are
   not proof of the complete codec/processing dispatcher.
6. **Native audio sink:** connect complete FSI frames to QEMU's audio
   output API through a bounded frame queue, with backpressure, underrun
   policy and format conversion at the audio device boundary. Keep
   guest DSP/FSI sample timestamps driven by virtual time, not host audio
   callback cadence. Support QEMU audio backend selection and a deterministic
   WAV capture test; verify real Linux/Windows output and the Exword speaker
   route. ClassPad has no wired speaker on this board configuration.
7. **Portability and accuracy:** WASM needs an in-process device or a
   supported portable execution path, not a loaded native TCG plugin.
   Add a single-thread mode for hosts without native worker threads.
   Differential tests cover a subset of ISA encodings, not all silicon
   behavior. Calibrate actual instruction, memory and bus latency against
   hardware traces, and validate remaining opcodes and codec services.

The existing build.yml uses packaged Linux and Windows artifacts for core
and USB-renderer tests. ROM-dependent stock/audio tests remain local until
a legally redistributable fixture and complete deterministic tests exist.
