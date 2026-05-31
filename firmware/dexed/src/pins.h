#pragma once

// Pin map for the xiao-amy-synth breakout.
//
// Xiao RP2350 silkscreen labels -> Arduino-Pico GPIO numbers. The GPIO
// numbers are what AMY's amy_config_t expects (it talks raw GPxx, not
// Arduino Dxx).
//
//   Left side (top -> bottom)         Right side (top -> bottom)
//   --------------------------         --------------------------
//   D0  A0  GP26  Pot1                 5V   VIN
//   D1  A1  GP27  Pot2                 GND  GND
//   D2  A2  GP28  Pot3                 3V3  3V3
//   D3      GP5   SW1                  D10  GP3   LRCK -> PCM5102A LCK
//   D4      GP6   SW2                  D9   GP4   DIN  -> PCM5102A DIN
//   D5      GP7   NeoPixel data        D8   GP2   BCK  -> PCM5102A BCK
//   D6  TX  GP0   MIDI TX (Serial1)    D7   RX    GP1  MIDI RX (Serial1)
//
// I2S note: Arduino-Pico's PIO I2S driver requires LRCLK == BCLK + 1.
// We satisfy that here: BCK = GP2, LRCK = GP3. PCM5102A runs without
// MCLK (internal PLL), so i2s_mclk stays -1.

namespace pins {

// Pots (ADC inputs)
constexpr int POT1 = 26;  // A0
constexpr int POT2 = 27;  // A1
constexpr int POT3 = 28;  // A2

// Buttons (active-low, internal pull-ups)
constexpr int SW1  = 5;   // D3
constexpr int SW2  = 6;   // D4

// 3 chained WS2812 NeoPixels
constexpr int NEOPIXEL_DATA = 7;  // D5
constexpr int NEOPIXEL_COUNT = 3;

// MIDI TRS (Type A wiring) via UART0 / Serial1
constexpr int MIDI_TX = 0;  // D6
constexpr int MIDI_RX = 1;  // D7

// I2S to PCM5102A
constexpr int I2S_BCK  = 2;  // D8  - bit clock
constexpr int I2S_DIN  = 4;  // D9  - serial data (MCU -> DAC)
constexpr int I2S_LRCK = 3;  // D10 - word-select (must be BCK + 1)

}  // namespace pins
