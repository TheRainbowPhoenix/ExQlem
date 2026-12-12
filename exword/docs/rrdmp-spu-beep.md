# RRDMP add-in and the SPU2 beep test (status)

## Installing RRDMP in the emulated drive
Add-ins live on the internal drive, not the SD card: copy the `RRDMP/` files
(`diction.htm fileinfo.cji infodp5.htm infogt5.htm rrdmp.d01`) to
`<store>/DRV0/RRDMP/_CONTENT/` (plus an empty `_USER/`) and boot with
`fsmirror=<store>`. After the first-boot wizard, Library -> 本体保存辞書 lists
"EX-WORD ROM RAM DUMPER". Selecting it with Enter currently returns to the list
without opening `rrdmp.d01` (no `.d01` open is ever traced), so the add-in UI is
not reachable yet; the loader's launch path is the next thing to trace.

## Running the same ROM calls without the UI
`exword/tools/spu_beep.py` runs the routines RRDMP's S/B modes call
(`0x80061334` SPU2/DSP init, `0x80061988` DSP1 beep start) from a RAM stub with
interrupts masked, with the native FSI sink writing a WAV.

## Result (feat/exword-fsi-audio build)
* Both ROM routines return; no crash.
* The plugin refuses to start DSP0: the ROM programs
  `PBANKC0=0xf8 PBANKC1=0xff03 XBANKC0=0xfc XBANKC1=0xff01`, the plugin only
  accepts 255/0xff00/255/0xff00. The refusal now prints the values.
* `SPU_ACCEPT_BANKS=1` (diagnostic only) starts DSP0 with the full-size memory
  model anyway; DSP1 is never started and no FSI frame is produced (`frames=0`,
  WAV is header only). So no audio has been demonstrated.
* Needed: partitioned PRAM/XRAM bank model for these values, DSP1 start and the
  mailbox/DMA path used by the beep command.

## Test-menu sweep (iDEC AUDIO CHECK, MANUAL MENU -> 6 -> 6)
Running a factory sample ("2. computer") with the plugin and the new trace
switches (`SPU_TRACE=1`, `SPU_TRACE_MEM=1`) shows what the ROM really does:

* Bank profile written by the ROM: PBANKC0=0xf8 PBANKC1=0xff03 XBANKC0=0xfc
  XBANKC1=0xff01 (shared page 0xfe2ffc00, ctl+000/004/010/014).
* Firmware download for DSP0 through DMA channels at ctl+200..: ROM 0x13e144 ->
  0xfe200000 (0x2cc5 words), 0x149458 -> 0xfe240000 (0x7729), 0x1670fc ->
  0xfe280000 (0x794). Then ctl+118/11c/134/138, reset ctl+100/104 released.
* Clock: the ROM clears MSTPCR bit 11 (cpg+38 -> 0xfffff7af) and selects SPU
  clock source 3 with divider 4 (cpg+3c = 0x183). The plugin assumed gate bit
  9 and left source 3 unmapped, so SPU clock was 0 and DSP0 never got cycles.
  `SPU_MSTP_MASK=0x800 SPU_CLK_SRC3_HZ=117964800` gives 29.49 MHz and DSP0 now
  runs its init (4582 cycles) and parks in IDLE (stop=2) at PM 0x1f9c.
* After that the ROM sends nothing to the DSP: no stores to DSP memory or the
  control page, `Audio_RunPlayback` returns 0 quickly. The ROM driver is
  interrupt driven (INTC IMR3 0xc, `SPU2DSP*_HANDLE_MAILBOX_EVENT` reads
  IEVENTC/COM1 and DSP X:0x80..); the plugin cannot raise SH4 interrupts, so the
  DSP->SH4 "ready" handshake never happens and the ROM silently skips commands.
  `SPU2DSP1_START_BEEP` likewise only runs when 0x8c007f44 has bit 0 set and bits
  25/20 clear, which needs that handshake plus a loaded DSP1 firmware.
* Needed next: SH4 interrupt delivery from the SPU2 (IEVENT/IESET/IMASK + INTC),
  DSP1 firmware load/start, COM0/COM1 mailbox registers.

## Findings from the Yamero / library-player bring-up

* **Clock gate fix.** `SPUCLKCR` bit 8 is the gate, bit 7 selects PLL1/PLL2 and bits 5:0 are the
  divider; `MSTPCR2` bit 9 is the SPU module stop. With the ROM's 0x83 write the SPU runs at
  PLL2/4 (29.49 MHz). The old model mixed the gate bit into the source index, so the SPU never ran.
* **IECLRD propagation.** A DSP write to its IECLRD cell (0xff4c) must also clear the host-side
  IESETD bit 16, otherwise the ROM's "wait for IESETD[16] clear" stalls the second command to a core.
* **Boot and mailbox.** Both DSPs boot through the stock handshake (COM0 0x500000 / 0x500001, reply
  0x600000). SH4 writes arguments to the X window, sets COM0 = 0x100000|n and IESETD bit 16. The DSP
  answers COM0 = 0x200000|n and COM1 = 0x100000|n. The ROM polls these, so true SH4 interrupts are
  not needed for the driver to proceed.
* **DSP0 start-stream DMA.** SBAR = ring base >> 8, SAR = low 24 bits of the SDRAM address,
  DAR = byte offset into the X window (0x40000 + 4 * word), TCR = count of 32-bit source units
  (the firmware advances SAR by 4 * TCR), CHCR = 0x7301, LSA/LEA = X ring bounds. The source bytes are
  repacked three per 24-bit X word, so TCR 0x30 moves 0x40 words, a quarter of the 0x100-word ring.
  The ring holds the raw id2 payload after the 4-byte header, behind a 0x20 byte zero prefix.
* **DMA completion.** Channel c completes as IEVENT bit 4*c (bits 0, 4, 8), routed to vector 3, the
  same PM 0x1fa3 entry (handler 0x14da) as the mailbox. It is not bit 21. The bit-21 callback
  (PM 0x21e) polls IO ff10+core, a separate status port, and is a different source.
* **Firmware structure.** DSP0 runs an event scheduler: event flags in X:2976..2978, a handler
  table at X:2936 (event 0 = mailbox PM 0xae, 1 = ff10 port PM 0x1e1, 2 = stream PM 0x4fc,
  3 = PM 0x57a), and a DMA channel queue at X:2999/29b9. With the repack fix the ring is filled by
  four DMAs.
* **Working path.** DSP1 key-click beep (command 0x100009) reaches FSI and the native sink as a real
  square wave.
* **Open blocker.** After the four ring-fill DMAs DSP0 idles (PC 0x1f9c) and never decodes, so it
  never sends the 0x01008900 "block consumed" message the ROM waits for. The stream task (PM 0x4fc /
  0x57a) is waiting on something not yet identified. Candidates are the ff10/ff11 port, the
  bus-through registers ff56..ff5d (SPUSTS) towards DSP1, or an event raised by the output side.

## CPU73050 emulator cross-check

The CPU73050 decompilation models only the SH4-side SPU2 registers and the SH4-driven DMA. It does not
execute the DSPs. Useful facts from it: SPUSTS0/1 reset to 0x300000 (writable mask 0x780000), and the
SPU2 DMA steps its pointers by 4 bytes per transfer. The plugin now seeds SPUSTS with 0x300000
(env `SPU_NO_STS` disables it); that alone does not wake the DSP0 decoder.

Debug aid: `SPU_PCHITS=1` prints the first time each core fetches a listed PM address (list in
`native_core.c`). In the Yamero run DSP0 enters the codec worker callback PM 0xb99 but never reaches the
frame decoder (0xa59 -> 0x1af3) or the 0xd39/0xd90/0xdaa method handlers.

## DSP0 now decodes real iDEC2 frames

The earlier `SPU_PCHITS` conclusion was wrong: the tracer hooked only one of two execution paths. It now
hooks `execute_instruction`. Corrected result for the Yamero run (DSP0, `SPU_PACK=0` default):

* The mailbox config (0xd39 -> 0x6c5 -> 0x7e3), stream task (0x4fc, 0x57a), codec worker (0xb99 -> 0xca7)
  and the frame decoder chain 0xa59 -> 0x1af3 -> 0x282b (arithmetic payload decoder) -> 0x2331 (frame
  synthesis) all execute.
* Byte order matters. Big-endian 3-byte packing (`b0<<16|b1<<8|b2`) passes the CRC-16 (0x1021) check at
  PM 0x1b0d and reaches synthesis. `SPU_PACK=1` (little endian) fails before synthesis.
* The ring engine keeps its own write position inside LSA..LEA; the firmware rewrites DAR with the ring
  start before each refill. The plugin continues from the previous end (`SPU_RINGPTR` disables).
* Without a refill beyond the first 0xc0 words, frame 2 starves and the decoder posts error -203 (CRC
  mismatch) as message 0x080084 (`ffff35`). With `SPU_PREFILL=1` (stages the whole ring) there is no
  error; the position reply goes to state 2 with 0x184 words consumed.
* Still open: no output reaches FSI. DSP0 performs no bus-through or FSI IO in these runs, so the PCM
  hand-off (X output ring -> DMA -> SH4, or DSP0 -> DSP1) is not yet identified, and the refill after the
  ring wraps is not requested.

## DSP0 ring refill (flag-free model)

Findings from tracing the iDEC2 stream decoder on DSP0:

- DMA channel 0 writes 0x40 words (TCR 0x30 = 0xc0 source bytes, three bytes per 24-bit word, most
  significant first) at the DAR the firmware programmed. The firmware resets its input ring to its
  start (PM 0x18dd) whenever the ring drains and rewrites DAR to the ring start before each refill, so
  the model must use DAR as programmed. An earlier model that kept its own write pointer made the
  decoder read chunk 1 twice and fail with -203 (CRC mismatch) on frame 2.
- The refill check (PM 0x04f0) asks for ring capacity minus fill >= 0x100 bytes, i.e. the ring is
  refilled only when completely drained; fill is counted in bytes (0xc0 per chunk). The byte unpacker
  (PM 0xb2b) moves ring words into a 0x100-byte buffer and the decoder (PM 0xca7 -> 0xa59) runs only
  when 0x100 bytes are available; -200/-100 mean "need more data", other negative codes post
  message 0x080084.
- With this model DSP0 decodes consecutive frames (1af3 twice, 2331 six times in a Yamero run) with no
  error and the position reply moves to state 2.
- Open: after frame 2 the decoder's output-pending flag (value 0x300) never clears. PM 0xb05 copies
  PCM into an output ring and the output stream handler (event 3, PM 0x057a) should start a DMA that
  drains it, but no output stream is ever started, so decoding stops after four input chunks and
  nothing reaches DSP1 or the FSI.
