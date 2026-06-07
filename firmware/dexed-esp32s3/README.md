# Dexed firmware on Xiao ESP32-S3

Same DX7 engine (Synth_Dexed / MSFA) and same panel UX as the RP2350
build under `firmware/dexed/`, but targeting the Seeed XIAO ESP32-S3
on the AMY breakout. Goal: ≥ 8-voice polyphony at 44.1 kHz, exploiting
the ESP32-S3's mature I2S DMA driver, FreeRTOS, and 8 MB PSRAM.

> **Status: scaffold.** Compiles & flashes are unverified -- first
> build will likely need a tweak or two (TinyUSB init quirks on
> arduino-esp32, I2S driver version differences). Iterate from there.

## Hardware

Same PCB as the RP2350 build -- the Xiao footprint is identical, only
the silkscreen → GPIO mapping changes. Pin map is in `src/pins.h`:

| Silkscreen | Function                | ESP32-S3 GPIO |
| ---------- | ----------------------- | ------------- |
| A0         | Pot 1 (preset scroll)   | 1 (ADC1)      |
| A1         | Pot 2 (filter cutoff)   | 2 (ADC1)      |
| A2         | Pot 3 (master volume)   | 3 (ADC1)      |
| D3         | SW1 (next preset)       | 4             |
| D4         | SW2 (prev preset)       | 5             |
| D5         | 3× NeoPixel data        | 6             |
| D6         | MIDI TX (Serial1)       | 43            |
| D7         | MIDI RX (Serial1)       | 44            |
| D8         | I2S BCK                 | 7             |
| D9         | I2S DIN (MCU→DAC)       | 8             |
| D10        | I2S LRCK                | 9             |

The SW1/SW2 hardware bodge (pin 2 → GND) is the same -- see repo-root
`CLAUDE.md`.

## Synth_Dexed source

This firmware shares the Synth_Dexed submodule and `cmsis_shim` with
the RP2350 dexed build via `lib_extra_dirs = ../dexed/lib`. The
patches under `../dexed/patches/` are the same -- they fix Arduino.h
includes / `signed_saturate_rshift` / `getSamples` visibility, none of
which are RP2350-specific.

## Architecture

- **Core 0** (Arduino `loop()`): USB MIDI, UART MIDI, pots, buttons,
  NeoPixels, Serial debug.
- **Core 1** (FreeRTOS task, max priority): audio engine
  (`Synth_Dexed`) + I2S DMA writer via ESP-IDF's `driver/i2s.h`.
- **Inter-core**: a single FreeRTOS `QueueHandle_t` carrying packed
  `uint32` commands (MIDI / preset load / filter cutoff). Same packing
  scheme as the RP2350 firmware so the dispatcher logic ports
  straight across.

## Build / flash

```bash
cd firmware/dexed-esp32s3
pio run -t upload
pio device monitor
```

ESP32-S3 boards usually don't need a manual BOOTSEL -- esptool
auto-resets. If the flash fails, hold BOOT then tap RESET.

## Polyphony targets

| Build path                           | Polyphony |
| ------------------------------------ | --------- |
| firmware/dexed (RP2350 arduino-pico) | 4 voices  |
| Pico2Dexed (RP2350 + Pico SDK)       | 10 voices |
| **firmware/dexed-esp32s3 (this)**    | **8-12 voices target** |
| MicroDexed (ESP32 + I2S codec board) | 12-16 voices |

If 8 voices runs clean, bump to 10, then 12.
