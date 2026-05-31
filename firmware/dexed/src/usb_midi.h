#pragma once

#include <stdint.h>

namespace usb_midi {

// Callback fired for each complete MIDI message reassembled from USB.
// `data` points to a buffer of `len` raw MIDI bytes (status + data).
// Sysex bodies are dropped for now.
using MidiCallback = void (*)(const uint8_t *data, uint8_t len);

// Initialize USB MIDI as a composite device alongside USB CDC (Serial).
// `port_name` is the string the host sees as the MIDI port (must remain
// valid for the device's lifetime; a static literal is fine).
void begin(const char *port_name = nullptr);

// Register the callback that receives reassembled MIDI messages. Must
// be set before tick() will forward anything.
void on_midi(MidiCallback cb);

// Drain any inbound USB MIDI bytes and forward complete messages via
// the registered callback. Call from loop(). Returns the count of
// messages forwarded this tick.
unsigned tick();

// True once the USB host has enumerated the device.
bool mounted();

// Block (with timeout) until the USB host enumerates the device.
void wait_for_mount(uint32_t timeout_ms);

// Service the TinyUSB device task; safe to call every loop iteration.
void poll();

}  // namespace usb_midi
