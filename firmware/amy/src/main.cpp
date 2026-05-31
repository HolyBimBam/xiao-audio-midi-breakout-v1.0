// xiao-amy-synth -- firmware for the Xiao RP2350 + AMY breakout.
//
// Audio:    PCM5102A I2S DAC (no MCLK, internal PLL)
// MIDI in:  TRS Type A on UART0 (Serial1, AMY-managed) AND USB-C device
//           class (Adafruit TinyUSB), both routed into AMY.
// MIDI out: TRS Type A on UART0 (AMY-managed).
// UI:       3 pots -> MIDI CC into AMY, 2 buttons -> patch +/- and panic,
//           3 NeoPixels for status / patch / MIDI activity.

#include <Arduino.h>
#include <AMY-Arduino.h>

#include "pins.h"
#include "controls.h"
#include "leds.h"
#include "usb_midi.h"

// ---------- AMY interaction helpers ----------

// AMY's default_synths feature installs the Juno-ish synth on MIDI ch 1
// and the drum kit on ch 10. We drive ch 1 from the panel controls.
static constexpr uint8_t PANEL_MIDI_CHANNEL = 1;  // 1..16

// Standard MIDI CC numbers AMY's default synth responds to.
static constexpr uint8_t CC_FILTER_CUTOFF    = 74;
static constexpr uint8_t CC_FILTER_RESONANCE = 71;
static constexpr uint8_t CC_VOLUME           = 7;

static const uint8_t POT_TO_CC[3] = {
    CC_FILTER_CUTOFF,
    CC_FILTER_RESONANCE,
    CC_VOLUME,
};

static uint8_t current_patch = 0;        // 0..127, panel-tracked
static constexpr uint8_t MAX_PATCH = 127;

static void inject_midi3(uint8_t status, uint8_t d1, uint8_t d2) {
    uint8_t msg[3] = {status, d1, d2};
    amy_event_midi_message_received(msg, 3, /*sysex=*/0, /*time=*/0);
}

static void send_cc(uint8_t cc, uint8_t value7) {
    inject_midi3(0xB0 | ((PANEL_MIDI_CHANNEL - 1) & 0x0F), cc, value7 & 0x7F);
}

static void send_program_change(uint8_t patch) {
    uint8_t msg[2] = {(uint8_t)(0xC0 | ((PANEL_MIDI_CHANNEL - 1) & 0x0F)),
                      (uint8_t)(patch & 0x7F)};
    amy_event_midi_message_received(msg, 2, 0, 0);
}

static void all_notes_off() {
    // CC 123 = All Notes Off on the current channel
    send_cc(123, 0);
}

// ---------- control callbacks ----------

static void on_pot(uint8_t index, uint8_t value7) {
    if (index >= 3) return;
    send_cc(POT_TO_CC[index], value7);
    leds::flash(leds::SLOT_STATUS, 0, 20, 0, 30);
}

static void on_button(uint8_t index, bool pressed) {
    if (!pressed) return;  // act on press edge only
    switch (index) {
        case 0: {  // SW1 -- next patch
            current_patch = (current_patch + 1) & MAX_PATCH;
            send_program_change(current_patch);
            // patch indicator: hue cycles roughly with patch number
            uint8_t hue = current_patch * 2;
            leds::set(leds::SLOT_PATCH, hue, 255 - hue, 80);
            leds::flash(leds::SLOT_STATUS, 0, 0, 80, 60);
            break;
        }
        case 1: {  // SW2 -- panic / all notes off
            all_notes_off();
            leds::flash(leds::SLOT_STATUS, 80, 0, 0, 120);
            break;
        }
    }
}

// ---------- AMY config ----------

static void start_amy() {
    amy_config_t cfg = amy_default_config();

    // Light startup tone so you immediately know audio is alive.
    cfg.features.startup_bleep = 1;
    // Install Juno-ish synth on ch 1, drums on ch 10. We rely on this.
    cfg.features.default_synths = 1;
    // We don't have audio in on this breakout.
    cfg.features.audio_in = 0;

    cfg.audio = AMY_AUDIO_IS_I2S;
    cfg.i2s_bclk = pins::I2S_BCK;
    cfg.i2s_lrc  = pins::I2S_LRCK;  // must be BCK + 1 on Pico
    cfg.i2s_dout = pins::I2S_DIN;   // MCU DOUT -> DAC DIN
    cfg.i2s_din  = -1;
    cfg.i2s_mclk = -1;              // PCM5102A doesn't need MCLK

    // TRS Type A wired MIDI; AMY drives Serial1 for us.
    cfg.midi = AMY_MIDI_IS_UART;
    cfg.midi_out = pins::MIDI_TX;
    cfg.midi_in  = pins::MIDI_RX;

    amy_start(cfg);
}

// ---------- Arduino entry points ----------

void setup() {
    // USB MIDI must be initialised before USB enumerates so the host sees
    // a composite device (CDC + MIDI). begin() also pokes a re-enumeration
    // if needed.
    usb_midi::begin();

    // USB CDC for debug. Don't block on it -- the synth must run headless.
    Serial.begin(115200);

    leds::begin();
    leds::set(leds::SLOT_STATUS, 0, 0, 30);   // dim blue = booting

    start_amy();

    controls::begin();
    controls::on_pot(on_pot);
    controls::on_button(on_button);

    // Boot signature: patch slot dim green, status idle white-ish.
    leds::set(leds::SLOT_PATCH,  10, 30, 0);
    leds::set(leds::SLOT_MIDI,   0,  0,  0);
    leds::set(leds::SLOT_STATUS, 5,  5,  5);

    // Send the initial program change so AMY's synth state matches the
    // panel's tracked patch index.
    send_program_change(current_patch);
}

void loop() {
    // AMY must be pumped every loop iteration. It handles MIDI parsing
    // off Serial1 (TRS in) and audio rendering to the I2S engine
    // internally. USB MIDI is drained separately and forwarded into AMY.
    amy_update();

    unsigned usb_msgs = usb_midi::tick();
    if (usb_msgs) {
        leds::flash(leds::SLOT_MIDI, 0, 80, 80, 40);
    }

    controls::tick();
    leds::tick();
}
