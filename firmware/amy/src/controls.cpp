#include "controls.h"
#include "pins.h"

#include <Arduino.h>

namespace controls {

namespace {

constexpr int NUM_POTS = 3;
constexpr int NUM_BTNS = 2;

constexpr int POT_PINS[NUM_POTS] = {pins::POT1, pins::POT2, pins::POT3};
constexpr int BTN_PINS[NUM_BTNS] = {pins::SW1,  pins::SW2};

// 7-bit values with a small hysteresis to keep CC traffic quiet.
constexpr uint8_t POT_DEADBAND = 1;

// 5 ms is enough for a clean tactile switch; we just sample at that rate.
constexpr uint32_t BTN_DEBOUNCE_MS = 5;

struct PotState {
    uint8_t last7;     // last emitted 7-bit value
    uint16_t ema;      // 12-bit smoothed reading (Q4.8-ish)
    bool seeded;
};

struct BtnState {
    bool last_stable;     // true = pressed
    bool last_raw;
    uint32_t last_edge_ms;
};

PotState pots[NUM_POTS];
BtnState btns[NUM_BTNS];

PotCallback pot_cb = nullptr;
ButtonCallback btn_cb = nullptr;

uint16_t read_pot_raw(int pin) {
    // Arduino-Pico's analogRead returns 0..1023 by default (10-bit).
    // The RP2350 ADC is 12-bit; we ask for 12 explicitly for headroom.
    return analogRead(pin);
}

}  // namespace

void begin() {
    analogReadResolution(12);
    for (int i = 0; i < NUM_BTNS; ++i) {
        pinMode(BTN_PINS[i], INPUT_PULLUP);
        btns[i].last_stable = false;
        btns[i].last_raw = false;
        btns[i].last_edge_ms = 0;
    }
    for (int i = 0; i < NUM_POTS; ++i) {
        pots[i].last7 = 0xFF;  // force initial emit
        pots[i].ema = 0;
        pots[i].seeded = false;
    }
}

void on_pot(PotCallback cb)        { pot_cb = cb; }
void on_button(ButtonCallback cb)  { btn_cb = cb; }

void resync() {
    // Reset each pot's last-emitted 7-bit value to an impossible value
    // so the next tick() comparison is guaranteed to exceed the
    // deadband and re-fire the callback.
    for (int i = 0; i < NUM_POTS; ++i) {
        pots[i].last7 = 0xFF;
    }
}

void tick() {
    const uint32_t now = millis();

    // --- pots ---
    for (int i = 0; i < NUM_POTS; ++i) {
        uint16_t raw = read_pot_raw(POT_PINS[i]);  // 0..4095
        if (!pots[i].seeded) {
            pots[i].ema = raw;
            pots[i].seeded = true;
        } else {
            // simple 1/4 EMA: ema += (raw - ema) >> 2
            pots[i].ema = pots[i].ema + ((int32_t)raw - (int32_t)pots[i].ema) / 4;
        }
        uint8_t v7 = pots[i].ema >> 5;  // 12-bit -> 7-bit
        uint8_t diff = (v7 > pots[i].last7) ? (v7 - pots[i].last7)
                                            : (pots[i].last7 - v7);
        if (diff > POT_DEADBAND) {
            pots[i].last7 = v7;
            if (pot_cb) pot_cb((uint8_t)i, v7);
        }
    }

    // --- buttons ---
    for (int i = 0; i < NUM_BTNS; ++i) {
        bool raw = (digitalRead(BTN_PINS[i]) == LOW);
        if (raw != btns[i].last_raw) {
            btns[i].last_raw = raw;
            btns[i].last_edge_ms = now;
        }
        if (raw != btns[i].last_stable &&
            (now - btns[i].last_edge_ms) >= BTN_DEBOUNCE_MS) {
            btns[i].last_stable = raw;
            if (btn_cb) btn_cb((uint8_t)i, raw);
        }
    }
}

}  // namespace controls
