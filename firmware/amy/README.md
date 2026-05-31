# AMY firmware for the XIAO AUDIO+MIDI BREAKOUT V1.0

Reference firmware that runs [AMY](https://github.com/shorepine/amy) on
the breakout. Played via TRS MIDI **or** USB-C MIDI, audio out through
the on-board PCM5102A, panel controls mapped to MIDI CC.

AMY itself supports the RP2350 upstream. This firmware is the glue: pin
config, USB MIDI device class, pot/button → MIDI CC mapping, NeoPixel
status. AMY is included as a git submodule at `lib/AMY` pointing at the
[HolyBimBam/amy](https://github.com/HolyBimBam/amy) fork.

## Build

Toolchain: PlatformIO + the [earlephilhower
arduino-pico](https://github.com/earlephilhower/arduino-pico) core via
the [maxgerhardt raspberrypi
platform](https://github.com/maxgerhardt/platform-raspberrypi).

```bash
# from the repo root, after cloning:
git submodule update --init --recursive

# build, flash, and watch the USB CDC console:
cd firmware/amy
pio run
pio run -t upload          # hold BOOTSEL on the Xiao the first time
pio device monitor         # 115200 baud
```

The USB stack is forced to `adafruit_tinyusb` in `platformio.ini` so the
device enumerates as a composite **CDC + MIDI** device: serial console
for debug plus a MIDI input/output port called *xiao-amy-synth*.

## How MIDI flows

```
TRS in (GP1, Serial1) ──┐
                        ├──> AMY's default synth (MIDI ch 1 + drums ch 10)
USB-C MIDI device   ────┘     ──>  PCM5102A I2S (GP2/3/4)  ──>  audio out
                              ──>  TRS out (GP0, Serial1)

panel (3 pots, 2 buttons) ──> CC74/71/7, program-change++, all-notes-off
```

- TRS MIDI is parsed by AMY itself (`amy_config.midi = AMY_MIDI_IS_UART`).
- USB MIDI is drained by `usb_midi.cpp`, reassembled into complete MIDI
  messages, and pushed into AMY via `amy_event_midi_message_received()`.

## Panel mapping

- **Pot 1 → preset scroll** (snaps to one of 7 preset zones)
- **Pot 2 → filter cutoff** (direct `amy_event.filter_freq_coefs`,
  audible only on osc-level presets; the patch presets carry their own
  filter)
- **Pot 3 → CC 7** (channel volume — AMY's only built-in CC route)
- **SW1**: next preset
- **SW2**: previous preset

Presets (defined in `src/main.cpp`'s `PRESETS[]`):

| idx | name       | type             | voices |
| --- | ---------- | ---------------- | ------ |
| 0   | Sine       | osc-level        | 4 |
| 1   | Saw LP     | osc-level + LPF  | 4 |
| 2   | Pulse LP   | osc-level + LPF  | 4 |
| 3   | Triangle   | osc-level + LPF  | 4 |
| 4   | Saw stack  | 2-osc + LPF      | 4 |
| 5   | DX7 #128   | AMY built-in patch | 3 |
| 6   | Cirrus*    | custom DX7 voice (`cirrus_patch.h`) → user patch 1024 | 2 |

Voice counts are tuned per-preset against the RP2350 osc budget: 4 for
DX7 freezes; 3 for Cirrus silently falls back to a default sine. See
`CLAUDE.md` in the repo root for the full breakdown.

LEDs:

- LED 0 — preset hue (and Cirrus install diagnostic: yellow=storing,
  magenta=loading, cyan=done)
- LED 1 — filter cutoff
- LED 2 — volume

Change any of this in `src/main.cpp`.

## Hardware bodge (required for buttons)

SW1 and SW2 don't work out of the box — the schematic has a 100 nF cap
+ 1 kΩ converging at the GPIO but neither switch terminal is wired to
GND. Solder a short wire from **pin 2 of each switch to GND** (pin 2 is
the cap-side terminal). After the bodge, the firmware's existing
`INPUT_PULLUP` logic works as-is. Details in the repo-root `CLAUDE.md`.

## Source layout

```
firmware/amy/
├── platformio.ini        PlatformIO project + USB stack selection
├── src/
│   ├── main.cpp          Arduino setup/loop, AMY config, preset table
│   ├── pins.h            Xiao silkscreen → RP2350 GPIO map
│   ├── controls.{h,cpp}  3 pot smoothing + 2 button debounce + resync()
│   ├── leds.{h,cpp}      NeoPixel state machine
│   ├── usb_midi.{h,cpp}  TinyUSB MIDI device + AMY forwarding
│   └── cirrus_patch.h    Embedded Cirrus DX7 voice as AMY wire string
└── lib/AMY/              git submodule -> HolyBimBam/amy
```

## Known TODO

- Persist last preset index to flash so power-cycle restores it.
- Calibrate the pots — 12-bit ADC has some offset/noise near 0 V and Vref.
- Optional: sysex pass-through on the USB MIDI path (currently dropped).

## License

Apache 2.0 (matches AMY).
