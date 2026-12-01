#pragma once

#include <stdint.h>

namespace usb_audio {

// USB Audio Class 2 capture device: the host sees a stereo 48 kHz / 16-bit
// input that carries the same signal as the DAC.

// Add the audio interface to the composite USB device. Call from setup()
// on core 0 together with the other USB interfaces. `name` must remain
// valid for the device's lifetime.
void begin(const char *name);

// Queue one stereo frame. Call from the audio core only. Never blocks;
// frames are dropped while the host is not recording.
void push(int16_t l, int16_t r);

}  // namespace usb_audio
