# Project notes for Claude / future you

## Hardware bodge required for buttons

On the v1.0 board the tactile switches (SW1/SW2) are not connected to the
Xiao at all. Two schematic errors:

- The switch nets are named `SWITCH1`/`SWITCH2`, but the Xiao header pins
  carry the net names `D3` and `SWITCH`, so no track joins them.
- The GND flag at switch pin 2 is an open stub, so the switches have no
  GND either.

**Fix (two wires per switch):**

- SW1: one side → Xiao left-row pad 4 (D3, GP5), other side → GND
- SW2: one side → Xiao left-row pad 5 (D4, GP6), other side → GND

Switch legs 1+2 are one side, 3+4 the other. A GND wire alone is not
enough. No firmware change needed; the firmwares already use GP5/GP6 with
`INPUT_PULLUP`:

- Idle: GPIO HIGH
- Press: GPIO LOW

Check with the firmware heartbeat: `sw1=1 sw2=1` idle, `0` while held.
Confirmed working with the dubsiren firmware (Dec 2026).

## AMY on RP2350 — what wedges and what doesn't

Discovered iteratively May 2026 while bringing up the AMY firmware. Every
"wedge" requires a power-cycle + manual BOOTSEL (hold BOOT while plugging
USB) to reflash.

- **`cfg.features.default_synths = 1` wedges the device** after a brief
  burst of audio buffer noise. The synth bring-up for Juno (patch 0) +
  DX7 (patch 128) + drums (ch 10) is more than this RP2350 build can
  survive. Use `default_synths = 0` and install synths manually with
  `amy_add_event` (synth = channel, num_voices, wave/oscs OR
  patch_number).
- **`cfg.features.startup_bleep = 1`** was also implicated. Leave off.
- **AMY's MIDI CC handler only routes CC 0 (bank) and CC 7 (volume)**.
  CC 70/71 → filter cutoff/resonance only routes when `default_synths`
  is on, which we can't use. Workaround: send `amy_event` with
  `filter_freq_coefs[COEF_CONST]` / `resonance` directly from the panel.
- **`amy_received_note_on` is commented out** in
  `lib/AMY/src/amy_midi.c`; notes route via `midi_msg_handler` and the
  default note mapping template `"i%iiM1n%nl%v"`. Don't rely on the
  commented path.
- **Voice-count ceilings** per synth installed on channel 1 (the panel
  channel):

  | preset type                  | stable | sine-fallback | freeze |
  | ---------------------------- | ------ | ------------- | ------ |
  | osc-level (1–2 oscs/voice)   | 4      |               | ≥ 8?   |
  | built-in DX7 (6 ops/voice)   | 3      |               | 4      |
  | Cirrus (8 oscs/voice)        | 2      | 3             | 4      |

  Tune `num_voices` per-preset — don't set it globally.

- **Cirrus patch** lives at `firmware/amy/src/cirrus_patch.h` as a
  ~600-byte AMY wire string (DX7 voice #4 from
  `DX7_Pads_with_Cirrus.syx`, converted via `lib/AMY/amy/fm.py`'s
  `AMYPatch.from_dx7`). It's stored at runtime as user patch number
  `1024` via `amy_add_message("u1024...")` the first time the user
  scrolls to that preset. State is RAM-only; the store re-runs each
  power cycle.

- **Boot timing matters.** `controls::tick()` emits its first pot
  callback on the FIRST loop() iteration, which lands *before*
  `start_amy()` has run (AMY init is deferred a few ticks past setup so
  we can paint LEDs first). If a pot callback installs a synth into an
  uninitialised AMY, things go silent or wedge. The fix in `main.cpp`:
  `on_pot` early-returns when `boot_stage != BOOT_DONE`, then
  `advance_boot` calls `controls::resync()` once boot completes so the
  real pot positions are applied at the right time.

## Build / flash

```bash
cd firmware/amy
pio run -t upload          # hold BOOTSEL the first time
pio device monitor         # 115200 baud; heartbeat prints sw1/sw2 raw state
```

If the firmware freezes (silent loop, no NeoPixel updates), USB stays
enumerated but BOOTSEL won't trigger automatically — unplug, hold the
BOOT button while plugging back in, then re-flash.

## Panel mapping (current)

| Control | Function |
| ------- | -------- |
| Pot 1   | Preset scroll (snaps to one of 7 zones) |
| Pot 2   | Filter cutoff (osc-level presets only; patch presets have their own filter) |
| Pot 3   | Volume (CC 7, AMY's only built-in CC) |
| SW1     | Next preset |
| SW2     | Previous preset |
| LED 0   | Preset hue / Cirrus install diagnostic (yellow=storing, magenta=loading, cyan=done) |
| LED 1   | Filter cutoff |
| LED 2   | Volume |
