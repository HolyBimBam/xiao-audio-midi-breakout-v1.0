// Minimal Arduino.h compat shim for the ESP-IDF (non-Arduino) build of
// the dexed firmware. Synth_Dexed's arduino-pico-compat patch added
// `#include <Arduino.h>` to compressor.h and dexed.cpp so they can use
// `boolean` and `constrain`. In the arduino-esp32 build, that pulls in
// the framework's real Arduino.h. In the ESP-IDF build, there's no
// real Arduino.h -- this tiny header takes its place and provides
// exactly the two symbols Synth_Dexed needs, nothing more.

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <esp_timer.h>

typedef bool boolean;
typedef uint8_t byte;

#ifndef constrain
#define constrain(amt, low, high) \
    ((amt) < (low) ? (low) : ((amt) > (high) ? (high) : (amt)))
#endif

// Arduino's millis() in terms of ESP-IDF's microsecond clock. Used by
// Synth_Dexed (dexed.cpp) for voice priority / age tracking.
static inline uint32_t millis(void) {
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}
