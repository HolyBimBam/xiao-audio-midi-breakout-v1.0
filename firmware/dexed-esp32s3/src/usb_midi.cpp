// USB MIDI on ESP32-S3 using arduino-esp32's built-in USBMIDI class
// (instead of Adafruit_TinyUSB, which doesn't reliably take over the
// USB controller on the Xiao ESP32-S3 board variant).
//
// Requires platformio.ini build flags:
//   -DARDUINO_USB_MODE=1            (native USB OTG, not USB-Serial-JTAG)
//   -DARDUINO_USB_CDC_ON_BOOT=1     (arduino-esp32 manages USB CDC for Serial)

#include "usb_midi.h"

#include <Arduino.h>
#include "USB.h"
#include "USBMIDI.h"

namespace usb_midi {

namespace {

USBMIDI midi_dev;
MidiCallback midi_cb = nullptr;
bool usb_started = false;

// Decode a USB MIDI Event Packet (4 bytes) into a raw 1/2/3-byte MIDI
// message. CIN (Code Index Number) in the low nibble of the header
// tells us how many bytes are valid.
//
// Returns the message length (1..3), or 0 if the packet should be
// dropped (sysex bodies, system common we don't handle, padding).
uint8_t decode_packet(const midiEventPacket_t& pkt, uint8_t out[3]) {
    uint8_t cin = pkt.header & 0x0F;
    out[0] = pkt.byte1;
    out[1] = pkt.byte2;
    out[2] = pkt.byte3;
    switch (cin) {
        case 0x8:  // note off
        case 0x9:  // note on
        case 0xA:  // poly aftertouch
        case 0xB:  // control change
        case 0xE:  // pitch bend
            return 3;
        case 0xC:  // program change
        case 0xD:  // channel aftertouch
            return 2;
        case 0xF:  // single-byte system common / real-time
            return 1;
        default:
            return 0;   // sysex fragments and other CINs we don't decode
    }
}

}  // namespace

void begin(const char *port_name) {
    USB.productName(port_name ? port_name : "xiao-dexed-esp32s3");
    USB.manufacturerName("PinkCloud Engineering");
    midi_dev.begin();
    USB.begin();
    usb_started = true;
}

void on_midi(MidiCallback cb) { midi_cb = cb; }

unsigned tick() {
    if (!usb_started) return 0;
    unsigned fwd = 0;
    midiEventPacket_t pkt;
    while (midi_dev.readPacket(&pkt)) {
        uint8_t buf[3];
        uint8_t len = decode_packet(pkt, buf);
        if (len > 0 && midi_cb) {
            midi_cb(buf, len);
            ++fwd;
        }
    }
    return fwd;
}

bool mounted() { return usb_started && USB; }

void wait_for_mount(uint32_t timeout_ms) {
    uint32_t deadline = millis() + timeout_ms;
    while (!mounted() && (int32_t)(deadline - millis()) > 0) {
        delay(1);
    }
}

void poll() {
    // arduino-esp32 runs the USB stack from its own task -- nothing
    // for us to do here.
}

}  // namespace usb_midi
