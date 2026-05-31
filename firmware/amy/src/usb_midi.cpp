#include "usb_midi.h"

#include <Arduino.h>
#include <Adafruit_TinyUSB.h>
#include <AMY-Arduino.h>

namespace usb_midi {

namespace {

Adafruit_USBD_MIDI midi_dev;

// Lengths for the MIDI status nibbles 0x8..0xF. -1 means "variable" (sysex).
int8_t status_len(uint8_t status) {
    switch (status & 0xF0) {
        case 0x80: case 0x90: case 0xA0: case 0xB0: case 0xE0: return 3;
        case 0xC0: case 0xD0: return 2;
        case 0xF0:
            switch (status) {
                case 0xF1: case 0xF3: return 2;
                case 0xF2:            return 3;
                case 0xF6: case 0xF8: case 0xFA: case 0xFB:
                case 0xFC: case 0xFE: case 0xFF: return 1;
                case 0xF0: case 0xF7: return -1;  // sysex framing
            }
            return 1;
    }
    return 0;
}

// USB MIDI delivers 4-byte event packets (CIN-prefixed); we instead use
// TinyUSB's byte-stream API (midi_dev.read()) and run a tiny status-byte
// reassembler so AMY sees complete messages.
struct Reassembler {
    uint8_t buf[4];
    uint8_t have = 0;
    int8_t  need = 0;     // 0 = waiting for status, -1 = inside sysex
    bool    sysex = false;

    void feed(uint8_t b, unsigned &fwd_count) {
        if (b & 0x80) {                           // status byte
            if (b == 0xF7 && sysex) {             // sysex end
                sysex = false; have = 0; need = 0;
                // Forwarding sysex content is out of scope for the panel
                // controller; AMY's UART path already handles real MIDI.
                return;
            }
            if (b >= 0xF8) {                      // realtime, no data
                uint8_t one = b;
                amy_event_midi_message_received(&one, 1, 0, 0);
                ++fwd_count;
                return;
            }
            if (b == 0xF0) { sysex = true; have = 0; need = -1; return; }
            buf[0] = b;
            have = 1;
            need = status_len(b);
            return;
        }
        // data byte
        if (sysex) return;                        // ignored, see above
        if (need <= 0 || have == 0) return;       // running status not used
        buf[have++] = b;
        if (have >= (uint8_t)need) {
            amy_event_midi_message_received(buf, have, 0, 0);
            ++fwd_count;
            have = 1;                             // keep status for running
        }
    }
};

Reassembler rasm;

}  // namespace

void begin() {
    // Bring up TinyUSB explicitly so we control init order. arduino-pico
    // would otherwise defer this until after setup() returns, but AMY
    // calls set_sys_clock_pll() during amy_start() which can leave USB
    // half-initialised if we let it overlap with the framework's auto
    // init. Order matters:
    //   1. TinyUSBDevice.begin(0)     -- bring up the stack
    //   2. midi_dev.begin()           -- add the MIDI interface
    //   3. Serial.begin()             -- add the CDC interface (handled
    //                                    by arduino-pico automatically
    //                                    once Serial is touched)
    //   4. wait for host enumeration
    //   5. THEN amy_start() can change sysclk safely
    if (!TinyUSBDevice.isInitialized()) {
        TinyUSBDevice.begin(0);
    }
    midi_dev.setStringDescriptor("xiao-amy-synth");
    midi_dev.begin();
}

void wait_for_mount(uint32_t timeout_ms) {
    uint32_t deadline = millis() + timeout_ms;
    while (!TinyUSBDevice.mounted() && (int32_t)(deadline - millis()) > 0) {
        TinyUSBDevice.task();
        delay(1);
    }
}

void poll() {
    TinyUSBDevice.task();
}

bool mounted() {
    return TinyUSBDevice.mounted();
}

unsigned tick() {
    if (!TinyUSBDevice.mounted()) return 0;
    unsigned fwd = 0;
    while (midi_dev.available()) {
        int v = midi_dev.read();
        if (v < 0) break;
        rasm.feed((uint8_t)v, fwd);
    }
    return fwd;
}

}  // namespace usb_midi
