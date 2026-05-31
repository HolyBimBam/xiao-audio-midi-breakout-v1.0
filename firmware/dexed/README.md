# Dexed firmware for the XIAO AUDIO+MIDI BREAKOUT V1.0

DX7 polyphony firmware using the **MSFA** engine (via Synth_Dexed, the
same code MicroDexed/MiniDexed run on). Target: 8–12 voice DX7 on the
Xiao RP2350 — substantially more than AMY's 3-voice DX7 ceiling on this
board.

> **Status: scaffold.** Hardware bring-up (I2S, MIDI, pots, LEDs,
> NeoPixels, USB MIDI) is in place. The audio engine is stubbed out
> behind a small `engine::` namespace in `src/main.cpp` so wiring real
> Synth_Dexed calls is a focused, contained change. Right now `render()`
> outputs silence so the I2S keeps streaming cleanly.

## Build / flash

Same toolchain as the AMY firmware:

```bash
cd firmware/dexed
pio run -t upload          # hold BOOTSEL the first time
pio device monitor         # 115200 baud
```

USB enumerates as a composite CDC + MIDI device named *xiao-dexed-synth*.

## Hardware

Identical to the AMY firmware — same pinout from `pins.h`, same button
bodge applies (pin 2 → GND, see repo-root `CLAUDE.md`).

## Panel mapping

| Control | Function |
| ------- | -------- |
| Pot 1   | Preset scroll (8 patches baked from `DX7_Pads_with_Cirrus.syx`) |
| Pot 2   | TBD live param (cutoff or detune once engine is wired) |
| Pot 3   | Volume (TBD via engine gain) |
| SW1     | Next preset |
| SW2     | Previous preset |

Presets live in `src/voices.h`, auto-generated from
`DX7_Pads_with_Cirrus.syx` — 8 selected pad voices: CIRRUS, CHORUS PAD,
CHUNG KUO, CLOUDS, DARK PAD, FADE IN, FATPAD 3, GLEE CLUB. Each is the
156-byte VCED format Synth_Dexed expects from
`loadVoiceParameters()`.

## What's left to do

1. **Pin Synth_Dexed.** Uncomment the `dcoredump/Synth_Dexed` line in
   `platformio.ini`. If the registry pull fails or the build chokes on
   arduino-pico, vendor the library under `lib/Synth_Dexed/` as a git
   submodule of a known-good commit.
2. **Implement the four `engine::` stubs** in `src/main.cpp`:
   - `begin()` → construct the engine at the requested sample rate.
   - `load_preset()` → `loadVoiceParameters(DEXED_PRESETS[idx])`.
   - `midi_in()` → dispatch note-on / note-off / CC / pitch bend.
   - `render()` → call `getSamples()` and duplicate mono → stereo.
3. **Validate polyphony.** Synth_Dexed exposes a `MAX_NOTES` constant
   — try 8 first; bump until CPU saturates (audible glitches).
4. **Wire Pot 2 to a live parameter.** Cutoff is the obvious choice; if
   the patch doesn't expose a global filter, use master detune or
   transpose instead.

## Why not just keep AMY?

AMY's FM is part of its general oscillator engine; on RP2350 it tops out
at ~3 voice DX7. MSFA was hand-optimised for embedded DX7 reproduction
and runs 8+ voices in the same CPU budget. We keep both firmwares side
by side — `firmware/amy/` for the general AMY workflow, `firmware/dexed/`
when polyphony or DX7 authenticity matters.
