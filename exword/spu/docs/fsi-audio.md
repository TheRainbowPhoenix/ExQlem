# Experimental FSI playback and DMA

The DSP core still executes arbitrary PRAM. No SCIF, host codec or renderer is
in the audio path. The current native QEMU audio bridge is opt-in and consumes
clocked FSI-A DAC effects from the existing plugin, not transmit issue effects.
It is an intermediate integration, not the finished native FSI hardware device.

```sh
SPU_FSI_A_SPEAKER=1 SPU_FSI_CORE=1 SPU_FSI_CHANNELS=2 \
SPU_FSI_RATE=8000 SPU_FSI_CLOCK_HZ=117964800 \
qemu-system-sh4eb -M exword,fsi-audiodev=fsi,fsi-rate=8000,fsi-channels=2 \
  -audiodev wav,id=fsi,path=out.wav,out.frequency=8000,out.channels=2,out.format=s16 \
  -plugin /path/to/spu_plugin.so -kernel /path/to/guest.elf
```

The board bridge maps the existing FSI-A data port (0xfe3c0024); it receives
signed 24-bit words from the plugin only after FIFO consumption. It converts
to signed 16-bit frames for QEMU and uses a bounded queue and AUD_write.
Direct CPU stores to this port are not yet clocked. The ClassPad cannot enable
the speaker. The test uses a SH4 ELF that uploads a synthetic DSP program and
checks 128 frames against exact PCM, without ROM or uploaded PCM.

SPU_DMA=1 enables the provisional DSP DMA model (word modes, fixed/circular
addresses, completion events). Unsupported packed and inter-DSP modes fail
rather than signal false completion. Transfer/arbitration timing is provisional.

SPU_FSI_REGISTER_IRQ=1 enables FSI INT_ST/IEMSK/IMSK routing (A vector 1,
B vector 2). The generic IRQ wrapper tests pass with either route. Real stock
scheduler refill remains unresolved: its masks remain cleared under the
current DOFF_ST model. Do not equate forced-IRQ diagnostics with a working
stock driver. Asynchronous preemption, full bank mapping and virtual-time
clock integration are also incomplete.

Both supplied ROM layouts have byte-identical six DSP images:
old offsets 13e144/149458/1670fc and 168f4c/1738f4/1750d4;
CY436 offsets 1604cc/16b7e0/189484 and 18b2d4/195c7c/19745c.
Stock beep command 0x82000 produces samples without input PCM.
The iDEC2 codec has not yet been decoded end to end.

Local tests: `test_dma.py`, `test_fsi_register_irq.py`, `test_clocked.py`,
`test_qemu_fsi.py`. The latter accepts --dac-only for testing the plugin on
a pre-bridge QEMU build. The existing build.yml tests the packaged artifacts.
No proprietary ROMs or streams are tracked.

The experimental register route also models DOFF_ST bits 20–21 as occupancy
state. Stock DSP1 now refills through its own vector 1 ISR. Set
SPU_FSI_PREFILL_WORDS=128 for the stock stereo test (256-word FIFO).
The inferred status encoding still needs hardware validation. The local
stock scheduler test captures 8000 stereo frames of the original beep,
and 8000 frames of direct PCM with actual DMA and no FIFO under/overflow.
The PCM waveform is not yet numerically correct: packing, rate conversion
and clock relationships still need validation. These are standalone-core
tests; the full-system stock scheduler has not yet been validated.

Run tests/test_stock_scheduler.py STOCK --out beep-output, or add --pcm.
