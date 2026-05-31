#pragma once

#include <stdint.h>

namespace usb_midi {

// Initialize USB MIDI as a composite device alongside USB CDC (Serial).
// Requires the Adafruit TinyUSB stack (set in platformio.ini).
void begin();

// Drain any inbound USB MIDI messages and forward them into AMY. Call
// from loop(). Returns the number of messages forwarded this tick (0 if
// nothing pending) so the caller can blink an activity LED.
unsigned tick();

// True once the USB host has enumerated the device.
bool mounted();

// Block (with timeout) until the USB host enumerates the device.
void wait_for_mount(uint32_t timeout_ms);

// Service the TinyUSB device task; safe to call every loop iteration.
void poll();

}  // namespace usb_midi
