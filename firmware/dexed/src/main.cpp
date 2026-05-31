// xiao-dexed-synth -- DX7 polyphony firmware for the Xiao RP2350 + AMY
// audio/MIDI breakout.
//
// Engine: Synth_Dexed (MSFA fork). Same hardware bring-up as the AMY
// firmware: PCM5102A I2S DAC on GP2/3/4, TRS Type-A MIDI on GP0/1 via
// Serial1, USB-C MIDI device, 3 pots + 2 buttons + 3 NeoPixels.
//
// STATUS (Jun 2026): scaffold. The audio render path and Synth_Dexed
// integration are stubbed -- engine wiring is the next step once we
// confirm Synth_Dexed builds for arduino-pico.

#include <Arduino.h>
#include <I2S.h>
#include <dexed.h>

#include "pins.h"
#include "controls.h"
#include "leds.h"
#include "usb_midi.h"
#include "voices.h"

#define DBG(s) do { if (Serial) Serial.println(s); } while (0)

// ---------- audio ----------
// PCM5102A wants standard I2S (Philips), 16-bit stereo. Arduino-Pico's
// PIO I2S engine REQUIRES LRCK == BCK + 1; the breakout satisfies that
// with BCK = GP2, LRCK = GP3. No MCLK (PCM5102A has an internal PLL).
static constexpr uint32_t SAMPLE_RATE = DEXED_SAMPLE_RATE;
static constexpr uint16_t BLOCK_SIZE = 64;

static I2S i2s(OUTPUT);

// ---------- engine adapter (stubbed) ----------
// Wraps Synth_Dexed so we can later swap to msfa directly or a
// different MSFA fork without rewriting the rest of main.cpp.
namespace engine {

void begin(uint32_t sample_rate);
void load_preset(uint8_t idx);             // pulls from voices.h
void midi_in(const uint8_t *data, uint8_t len);
void render(int16_t *stereo, uint16_t frames);  // 16-bit stereo interleaved

}  // namespace engine

// ---------- preset state ----------
static uint8_t preset_idx = 0;

// ---------- pot / button callbacks ----------

static void on_pot(uint8_t index, uint8_t value7) {
    if (index >= 3) return;
    uint8_t v = 127 - value7;  // pots are wired CW = lower 7-bit value

    switch (index) {
        case 0: {  // pot 1 -- preset scroll
            uint8_t new_idx = ((uint16_t)v * DEXED_PRESET_COUNT) / 128;
            if (new_idx >= DEXED_PRESET_COUNT) new_idx = DEXED_PRESET_COUNT - 1;
            if (new_idx != preset_idx) {
                preset_idx = new_idx;
                engine::load_preset(preset_idx);
                if (Serial) {
                    Serial.print("[preset] ");
                    Serial.print(preset_idx);
                    Serial.print(": ");
                    Serial.println(DEXED_PRESET_NAMES[preset_idx]);
                }
            }
            uint8_t hue = (preset_idx * 53) & 0xFF;
            leds::set(leds::SLOT_STATUS, hue, 255 - hue, 80);
            break;
        }
        case 1: {  // pot 2 -- TODO: cutoff or another live param
            leds::set(leds::SLOT_PATCH, 80, 255 - v * 2, v * 2);
            break;
        }
        case 2: {  // pot 3 -- volume (TODO: master gain on engine)
            leds::set(leds::SLOT_MIDI, v * 2, 80, 200);
            break;
        }
    }
}

static void on_button(uint8_t index, bool pressed) {
    if (!pressed) return;
    if (index == 0) {  // SW1 -- next preset
        preset_idx = (preset_idx + 1) % DEXED_PRESET_COUNT;
        engine::load_preset(preset_idx);
        leds::flash(leds::SLOT_PATCH, 60, 60, 255, 200);
    } else if (index == 1) {  // SW2 -- prev preset
        preset_idx = (preset_idx == 0) ? (DEXED_PRESET_COUNT - 1) : (preset_idx - 1);
        engine::load_preset(preset_idx);
        leds::flash(leds::SLOT_PATCH, 255, 60, 60, 200);
    }
}

static void on_usb_midi(const uint8_t *data, uint8_t len) {
    engine::midi_in(data, len);
}

// ---------- setup / loop ----------

static constexpr int XIAO_USER_LED = 25;  // active-low

void setup() {
    pinMode(XIAO_USER_LED, OUTPUT);
    digitalWrite(XIAO_USER_LED, LOW);   // ON: setup() entered

    usb_midi::begin("xiao-dexed-synth");
    usb_midi::on_midi(on_usb_midi);
    Serial.begin(115200);
    DBG("[boot] usb + serial up");

    // Bring LEDs up first so we always see a boot signature, even if
    // the engine setup later hangs.
    leds::begin();
    leds::set(leds::SLOT_STATUS, 255, 60,  0);   // amber
    leds::set(leds::SLOT_PATCH,  0,   255, 0);   // green
    leds::set(leds::SLOT_MIDI,   0,   60,  255); // blue
    leds::tick();
    DBG("[boot] leds up");

    controls::begin();
    controls::on_pot(on_pot);
    controls::on_button(on_button);
    DBG("[boot] controls up");

    // I2S to the PCM5102A. Arduino-Pico assumes LRCK = BCLK + 1.
    i2s.setBCLK(pins::I2S_BCK);
    i2s.setDOUT(pins::I2S_DIN);
    i2s.setBitsPerSample(16);
    i2s.setBuffers(4, BLOCK_SIZE * 2 /*stereo*/);
    i2s.begin(SAMPLE_RATE);
    DBG("[boot] i2s up");

    // Hardware MIDI on Serial1 (GP0 TX / GP1 RX).
    Serial1.setTX(pins::MIDI_TX);
    Serial1.setRX(pins::MIDI_RX);
    Serial1.begin(31250);
    DBG("[boot] uart midi up");

    engine::begin(SAMPLE_RATE);
    engine::load_preset(0);
    DBG("[boot] engine up; loaded preset 0");

    digitalWrite(XIAO_USER_LED, HIGH);  // OFF: setup() done
}

static int16_t audio_buf[BLOCK_SIZE * 2];  // stereo interleaved

void loop() {
    usb_midi::poll();
    usb_midi::tick();

    // Drain UART MIDI bytes. The reassembler in usb_midi.cpp is
    // engine-internal; for UART we use the same approach but cheaper:
    // forward raw bytes through a simple status-byte tracker. For now,
    // just batch full 3-byte messages.
    while (Serial1.available() >= 3) {
        uint8_t msg[3];
        msg[0] = Serial1.read();
        if ((msg[0] & 0x80) == 0) continue;   // not a status, skip
        // For 2-byte messages (PC, channel pressure) this discards the
        // next two bytes; fix when MIDI parsing matters. Engine stub
        // ignores everything for now.
        msg[1] = Serial1.read();
        msg[2] = Serial1.read();
        engine::midi_in(msg, 3);
    }

    // Render one audio block. The I2S driver blocks if the buffer is
    // full, so the engine effectively runs at audio rate.
    engine::render(audio_buf, BLOCK_SIZE);
    i2s.write((const uint8_t*)audio_buf, sizeof(audio_buf));

    controls::tick();
    leds::tick();
}

// ============================================================
// engine:: stub implementation. Replace with real Synth_Dexed
// calls (or msfa direct calls) once the library compiles on this
// target. Each stub function is the smallest API surface main.cpp
// needs from the synth engine.
// ============================================================
namespace engine {

// Polyphony. 8 voices is a common embedded DX7 target; can be bumped
// later once we measure CPU headroom. Each voice is 6 FM operators.
static constexpr uint8_t MAX_VOICES = 8;

static Dexed *dexed = nullptr;

void begin(uint32_t sample_rate) {
    dexed = new Dexed(MAX_VOICES, sample_rate);
    dexed->setMonoMode(false);
    dexed->activate();
}

void load_preset(uint8_t idx) {
    if (idx >= DEXED_PRESET_COUNT || !dexed) return;
    // loadVoiceParameters expects 156 bytes (155 VCED + 1 op-on flag).
    // The const_cast is safe -- the engine reads but doesn't modify.
    dexed->loadVoiceParameters(const_cast<uint8_t*>(DEXED_PRESETS[idx]));
    dexed->doRefreshVoice();
}

void midi_in(const uint8_t *data, uint8_t len) {
    if (!dexed || len == 0) return;
    uint8_t status = data[0] & 0xF0;
    switch (status) {
        case 0x90:  // note on
            if (len >= 3) {
                if (data[2] == 0) dexed->keyup(data[1]);
                else              dexed->keydown(data[1], data[2]);
            }
            break;
        case 0x80:  // note off
            if (len >= 3) dexed->keyup(data[1]);
            break;
        case 0xB0:  // control change
            if (len >= 3 && data[1] == 123 /* all notes off */) {
                dexed->panic();
            }
            // TODO: hook CC 7 -> master gain, CC 74 -> a live param.
            break;
        case 0xE0:  // pitch bend
            if (len >= 3) {
                uint16_t bend = (uint16_t)data[1] | ((uint16_t)data[2] << 7);
                dexed->setPitchbend(bend);
            }
            break;
        default:
            break;
    }
}

void render(int16_t *stereo, uint16_t frames) {
    if (!dexed) {
        for (uint16_t i = 0; i < frames * 2; ++i) stereo[i] = 0;
        return;
    }
    // Dexed is mono; render into the left channel of `stereo`, then
    // duplicate to the right.
    int16_t mono[BLOCK_SIZE];
    dexed->getSamples(mono, frames);
    for (uint16_t i = 0; i < frames; ++i) {
        stereo[2*i + 0] = mono[i];
        stereo[2*i + 1] = mono[i];
    }
}

}  // namespace engine
