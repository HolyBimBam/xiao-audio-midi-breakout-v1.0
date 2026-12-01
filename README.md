# XIAO AUDIO+MIDI BREAKOUT V1.0

*by **PINKCLOUD ENGINEERING***

A small breakout PCB that turns a [Seeed Xiao
RP2350](https://wiki.seeedstudio.com/xiao-rp2350/) into a usable little
audio/MIDI workstation.

The board is hardware-only — it doesn't impose any particular synth
engine, sampler, or sequencer. This repository ships the schematic plus
one reference firmware ([AMY](https://github.com/shorepine/amy) under
`firmware/amy/`); other firmware projects (samplers, drum machines,
chord generators, etc.) can live alongside it under `firmware/`.

## What's on the board

| Block         | Part                  | Notes                                  |
| ------------- | --------------------- | -------------------------------------- |
| MCU module    | Seeed Xiao RP2350     | Soldered to the Xiao headers           |
| Audio DAC     | TI PCM5102APWR        | I2S, internal PLL (no MCLK), 1/4 jack  |
| MIDI in       | TRS Type A jack       | H11L1S optoisolator front end          |
| MIDI out      | TRS Type A jack       | 1N4148 + series resistors, 3.3 V logic |
| USB           | Xiao's native USB-C   | Host or device, depending on firmware  |
| Controls      | 3× ALPS pots, 2× sw   | Pots low-pass filtered (10 k + 100 nF) |
| RGB LEDs      | 3× XL-1615 WS2812-S   | Daisy chained on one GPIO              |
| PWR indicator | Single LED            |                                        |

Schematic: [`hardware/schematic/XIAO_AUDIO_MIDI_BREAKOUT_SCHEMATIC.pdf`](hardware/schematic/XIAO_AUDIO_MIDI_BREAKOUT_SCHEMATIC.pdf).

## Pin map (Xiao silkscreen → RP2350 GPIO)

These are the pin assignments the breakout enforces — any firmware
running on this board has to use them.

| Side  | Label    | GPIO | Function on the breakout              |
| ----- | -------- | ---- | ------------------------------------- |
| Left  | A0       | 26   | Pot 1                                 |
| Left  | A1       | 27   | Pot 2                                 |
| Left  | A2       | 28   | Pot 3                                 |
| Left  | D3       | 5    | SW1 (tactile, active-low)             |
| Left  | D4       | 6    | SW2 (tactile, active-low)             |
| Left  | D5       | 7    | NeoPixel data (3 LEDs chained)        |
| Left  | D6 (TX)  | 0    | MIDI TX → TRS out (Serial1)           |
| Right | D7 (RX)  | 1    | MIDI RX ← TRS in (Serial1)            |
| Right | D8       | 2    | I2S BCK                               |
| Right | D9       | 4    | I2S DIN (MCU DOUT → DAC DIN)          |
| Right | D10      | 3    | I2S LRCK                              |

Hard constraints to keep in mind for any firmware:

- The PIO I2S engine on Arduino-Pico requires **LRCK = BCK + 1**. The
  board satisfies this with BCK = GP2, LRCK = GP3.
- The PCM5102A runs without an MCLK (it has an internal PLL). Don't
  configure one.
- MIDI on the TRS jacks is **Type A** wiring.

## Repository layout

```
.
├── README.md            this file
├── hardware/
│   └── schematic/       PDF schematic (EasyEDA source-of-truth lives
│                        outside the repo for now)
└── firmware/
    └── amy/             AMY synth firmware (see firmware/amy/README.md)
```

## Firmware examples

- [`firmware/amy/`](firmware/amy/) — AMY synth engine. PCM5102A I2S out,
  TRS Type A MIDI in/out, USB-C MIDI device, 3 pots, 2 buttons,
  NeoPixels. 7 presets (osc-level + DX7 builtin + custom Cirrus DX7
  voice). Tops out at 3-voice DX7 polyphony on this MCU.
- [`firmware/dexed/`](firmware/dexed/) — DX7 firmware using the MSFA
  engine (via Synth_Dexed). Targets 8–12 voice DX7 polyphony on the
  RP2350. **Scaffold only** as of June 2026; engine wiring is a small
  contained TODO in `src/main.cpp`.

- [`firmware/dubsiren/`](firmware/dubsiren/) — dub siren with tape echo
  (port of the Pink DubCat). SW1 triggers, SW2 steps through 8 presets,
  the pots set pitch / wobble / dub; hold SW2 for echo time / tone /
  volume. MIDI notes, CCs and clock sync. Also a USB audio input device
  (stereo 48 kHz) so the sound can be recorded straight over USB-C.

To add a new firmware, drop it under `firmware/<name>/` and add a row
above. The breakout's pin map is the same for all of them — see
[`CLAUDE.md`](CLAUDE.md) for AMY/RP2350 quirks and the SW1/SW2 hardware
bodge required for the buttons to work.

## License

Hardware (schematic / PCB): TBD — propose CERN-OHL-S v2 or CC-BY-SA 4.0.

Firmware examples: each subproject states its own; the AMY example
inherits AMY's Apache 2.0 licence.
