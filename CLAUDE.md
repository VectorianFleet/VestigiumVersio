# CLAUDE.md — VestigiumVersio

Real-time stereo convolution reverb. Platform reference: [../SKILLS.md](../SKILLS.md). Controls, install, tests: [README.md](README.md).

## Files

- `VestigiumVersio.cpp`: controls, LEDs, audio callback (pre-delay, tone, width, blend, limiter), overload guard.
- `vv_conv.h`: the convolver. Partition table and scheduling are explained at the top.
- `vv_render.h`: builds the reshaped IR in the main loop.
- `vv_fft.h`: complex FFT that runs in slices. `vv_bank.h`: reads the IR bank.
- `tools/build_ir_bank.py`: WAVs to `ir_bank.bin`, embedded by `ir_blob.cpp`. Its docstring defines the format.
- `tests/`: `run_tests.py` + `engine_cli.cpp` (engine), `firmware_cli.cpp` (whole firmware on VersioRack's shim).

## Things to know before changing it

- Audio block is **64**, not the usual 48. The partitions depend on it.
- All convolution runs in the audio callback, sliced by cost (`Level::Begin`). A wrong cost causes load spikes, not wrong output.
- `cur`/`pending`/`active` hand partitions from main loop to interrupt. The renderer writes only the slot that isn't `cur`, and only while `pending` is 0.
- `kMaxIr` (vv_conv.h) and `MAX_LEN` (build_ir_bank.py) must match.
- The convolver is L→L, R→R. Mono sources work because the hardware normals In R to In L (confirmed by the user).
- Structs in SDRAM must have no constructors (see ChambersVersio's CLAUDE.md).
- **Memory decides the CPU load.** SDRAM costs 65 cycles per cache line in a long run and 193 when jumping between rows (measured). So: short levels in DTCM/D2 SRAM, long levels in SDRAM read one partition at a time, with x, h0, h1 and the rings in separate 16 MB SDRAM banks (`ConvSdram`).
- Hot code runs from ITCM (`vestigium_qspi.lds`, copied by `itcm_init.cpp`). The bootloader runs apps from QSPI, which is too slow for it. ITCM starts at 0x400 because libDaisy's `CDC_Transmit_FS` goes through a null pointer before USB connects.
- newlib-nano's memcpy/memset work byte by byte. Use `CopyCx`/`ZeroCx` in audio code, and keep `-fno-tree-loop-distribute-patterns`.
- Work is spread over the blocks by cost. The levels measure their own costs (`Level::Learn`); without that, peaks reached 130 %.
- QSPI: 128 KB code, then the IR bank at 0x90060000 (7552 KB, filled by the converter). The bootloader can't write past 0x907BFFFF. `IRBANK` in the linker script and `BUDGET` in the converter must match.
- Measuring: `make LOG=1 BUILD_DIR=build_log` reports load, peak, per-level load and rebuild time over USB serial once a second. Sending `B` restarts it into the bootloader.
- `make clean` deletes `build/`. `backup/` holds the VortexVersio image that was on the module before.
- libDaisy and DaisySP are pinned to the same commits as ChambersVersio, not upstream HEAD.

## Measured on hardware (2026-12-31, Ambient hall, 5.97 s, log build)

- At rest: 67 % average, 84 % peak. During a rebuild with `fadeGroup` 6: 77 % and 97 %, rebuild 1.6 s. `fadeGroup` was then lowered to 4; not measured since.
- Not measured: other IRs, reverse and gated shapes, Size at the extremes.
