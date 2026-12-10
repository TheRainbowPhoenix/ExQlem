# Runtime invariants

The core is an instruction interpreter, independent of QEMU. Its public API
in native_core.h operates on an opaque per-DSP Core, decoded moves and ordered
effects. The compact private representation is an implementation detail.

## Instruction execution

- The PRAM write API decodes move fields into a compact entry. Raw PRAM
  instructions remain available for the instruction decoder.
- Register cells are normalized by width and alias. The staged write masks
  ensure operand reads see the old values; parallel writes are resolved
  together according to the modeled collision rules.
- MAC products are latched at issue and landed in the following instruction.
  Paired accumulator conflicts and shared-port behavior are handled in the
  pending-MAC paths. Hardware-loop state and delayed branches survive grants.
- One- and two-cycle instructions are accounted for separately. A short
  grant leaves credit rather than partially executing a two-cycle operation.
- Bus-through reads return a pending effect and stop execution at a host
  boundary. The host supplies the value using spu_read_done before resuming.
  Unsupported encodings and full effect buffers fault explicitly.

## Controller and concurrency

Each native worker exclusively owns one Core during a grant. The controller
waits for both workers before reading effects or changing state. Only the SH4
callback thread calls QEMU's physical-memory plugin APIs. CPU store callbacks
mirror changes into the appropriate core when it is safe to do so.

The current controller estimates clock grants from SH4 translation-block
instruction counts. It is not a virtual-clock device, bus arbiter or complete
hardware memory-ownership model. Do not treat modeled cycles as measured
hardware timing.

## FSI and interrupts

FIFO words are retained until complete frames drain at rational sample-clock
deadlines. DAC effects carry channel indexes and underrun markers. Sample
clock and IRQ routing are configured experimentally, not yet derived from
the actual hardware registers. External IRQ entry currently occurs at IDLE
boundaries. See clocked-audio.md for the supported experiments and limits.
