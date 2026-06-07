#pragma once

// Pin map for the xiao-dexed-esp32s3 firmware.
//
// Same Xiao breakout PCB as the RP2350 firmware, but the silkscreen
// labels (D0..D10, A0..A2) map to different GPIO numbers on Xiao
// ESP32-S3. The board fits the same socket; only the GPIO assignments
// differ.
//
//   Silkscreen   ESP32-S3 GPIO   Function on the breakout
//   ---------    -------------   ------------------------
//   A0/D0        GPIO1 (ADC1)    Pot 1
//   A1/D1        GPIO2 (ADC1)    Pot 2
//   A2/D2        GPIO3 (ADC1)    Pot 3
//   D3           GPIO4           SW1 (active-low; pin-2 of switch bodged to GND)
//   D4           GPIO5           SW2 (same bodge)
//   D5           GPIO6           NeoPixel data (3 LEDs chained)
//   D6 (TX)      GPIO43          MIDI TX -> TRS out (Serial1)
//   D7 (RX)      GPIO44          MIDI RX <- TRS in  (Serial1)
//   D8           GPIO7           I2S BCK
//   D9           GPIO8           I2S DIN  (MCU DOUT -> DAC DIN)
//   D10          GPIO9           I2S LRCK
//
// ESP32-S3 routes I2S through the GPIO matrix, so unlike the RP2350
// build we are NOT required to keep LRCK = BCK + 1. The pins above
// preserve the breakout's silkscreen ordering so the same PCB works
// unchanged.

namespace pins {

// Pots (ADC1 channels)
constexpr int POT1 = 1;
constexpr int POT2 = 2;
constexpr int POT3 = 3;

// Buttons (active-low, internal pull-ups; see hardware bodge in
// repo-root CLAUDE.md)
constexpr int SW1  = 4;
constexpr int SW2  = 5;

// 3 chained WS2812 NeoPixels
constexpr int NEOPIXEL_DATA  = 6;
constexpr int NEOPIXEL_COUNT = 3;

// MIDI TRS (Type A) via UART1 / Serial1
constexpr int MIDI_TX = 43;
constexpr int MIDI_RX = 44;

// I2S to PCM5102A (no MCLK -- internal PLL)
constexpr int I2S_BCK  = 7;
constexpr int I2S_DIN  = 8;
constexpr int I2S_LRCK = 9;

}  // namespace pins
