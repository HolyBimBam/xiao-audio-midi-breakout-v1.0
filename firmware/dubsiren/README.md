# Dub siren firmware for the XIAO AUDIO+MIDI BREAKOUT V1.0

Dub siren with tape echo on the Xiao RP2350. Port of the Pink DubCat
siren to this board's 3 pots + 2 buttons. Self-contained float DSP
(48 kHz, band-limited oscillator, LFO, ping-pong tape echo), no synth
library.

## Build / flash

```bash
cd firmware/dubsiren
pio run -t upload          # hold BOOTSEL the first time
pio device monitor         # 115200 baud; heartbeat prints sw1/sw2 raw state
```

USB enumerates as a composite CDC + MIDI + audio device.

## USB audio

The board is also a USB Audio Class 2 input device named
*xiao-dubsiren*: stereo, 48 kHz, 16-bit, same signal as the DAC
(including the volume setting). Select it as an input in the DAW or
recorder; no driver needed on macOS, Linux or Windows 10+.

Implementation notes (`src/usb_audio.cpp`):

- The Adafruit TinyUSB port ships with the audio driver off; it is
  switched on through `CFG_TUD_AUDIO*` build flags in `platformio.ini`.
  The `CFG_TUD_AUDIO_FUNC_1_DESC_LEN` / `N_AS_INT` / `CTRL_BUF_SZ` flags
  only exist to satisfy the older TinyUSB headers in the pico-sdk.
- Packet pacing (47 / 48 / 49 frames per USB frame, following the I2S
  clock) is done in the firmware. The driver's own flow control dropped
  audio for about half a second on the first stream after boot.
- `ffmpeg -f avfoundation` drops samples at its 512-frame buffer
  boundaries when recording this device; that is the recorder, not the
  stream. A CoreAudio recording is continuous.

## Hardware

Same pinout as the other firmwares (`src/pins.h`), same button bodge
applies (pin 2 → GND, see repo-root `CLAUDE.md`). Without the bodge both
buttons are dead: the heartbeat keeps showing `sw1=1 sw2=1` while a
button is pressed. The siren can still be played over MIDI then.

## Panel mapping

| Control | Function | Hold SW2 + turn |
| ------- | -------- | --------------- |
| Pot 1   | Pitch, 40 Hz … 2.5 kHz | Echo time, 30 ms … 1.5 s |
| Pot 2   | Wobble: LFO rate 0.1 … 25 Hz, depth grows with rate | Tone: echo loop filter, left darker, right thinner |
| Pot 3   | Dub: echo amount + feedback, up to 115 % (runaway) | Volume |
| SW1     | Siren: hold to sound, release = pitch dive | |
| SW2     | Tap = next preset | Hold = second pot layer |
| LED 0   | Preset colour (white while SW2 is held) | |
| LED 1   | Wobble (LFO) while the siren sounds | |
| LED 2   | Echo tempo | |

After switching layers a pot only takes over once it is moved, so the
other layer's values stay put. The same holds for MIDI CCs: a CC value
stays until the pot is turned again. Second-layer values start at echo
≈ 0.3 s, tone neutral, volume 80 % and are not saved across power
cycles.

## Presets

| # | Name | Wave | LFO |
| - | ---- | ---- | --- |
| 1 | classic siren | square | triangle |
| 2 | laser | saw | saw down |
| 3 | two-tone | sine | square |
| 4 | whoop | triangle | saw up |
| 5 | meow | saw → swept formant filter | sine |
| 6 | chatter | square | sample & hold |
| 7 | bomb | sine | saw down, deep |
| 8 | buzz alarm | saw | square |

Add or change presets in the `PRESETS` table in `src/main.cpp`.

## MIDI in (TRS Type A or USB, any channel)

- Note on/off plays the siren at the note pitch, velocity = level.
- CC 20–25 = pitch, wobble, echo time, dub, tone, volume.
- Program change selects the preset.
- MIDI clock syncs the echo time (1/32 … 1/2 note incl. dotted).

`PING_PONG` in `src/main.cpp` switches the echo to mono if the output
is used tip-only.
