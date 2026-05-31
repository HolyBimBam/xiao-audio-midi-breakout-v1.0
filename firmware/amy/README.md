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

- **Pot 1 → CC74** (filter cutoff)
- **Pot 2 → CC71** (resonance)
- **Pot 3 → CC7**  (channel volume)
- **SW1**: program change ++ on channel 1 (cycles patches 0..127)
- **SW2**: all-notes-off / panic

LEDs:

- LED 0 — status (flashes on CC, button events)
- LED 1 — current patch (hue tracks the patch number)
- LED 2 — MIDI activity (flashes on incoming USB MIDI messages)

Change any of this in `src/main.cpp`.

## Source layout

```
firmware/amy/
├── platformio.ini        PlatformIO project + USB stack selection
├── src/
│   ├── main.cpp          Arduino setup/loop, AMY config, callbacks
│   ├── pins.h            Xiao silkscreen → RP2350 GPIO map
│   ├── controls.{h,cpp}  3 pot smoothing + 2 button debounce
│   ├── leds.{h,cpp}      NeoPixel state machine
│   └── usb_midi.{h,cpp}  TinyUSB MIDI device + AMY forwarding
└── lib/AMY/              git submodule -> HolyBimBam/amy
```

## Known TODO

- Calibrate the pots — 12-bit ADC has some offset/noise near 0 V and Vref.
- Persist last patch index to flash so power-cycle restores it.
- Optional: sysex pass-through on the USB MIDI path (currently dropped).
- Optional: an `AMY_CUSTOM` oscillator that the panel modulates directly,
  for users who don't want MIDI CC mediation.

## License

Apache 2.0 (matches AMY).
