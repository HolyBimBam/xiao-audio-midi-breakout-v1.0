// xiao-dexed-synth -- DX7 polyphony firmware for the Xiao RP2350 + AMY
// audio/MIDI breakout.
//
// Engine: Synth_Dexed (MSFA fork). PCM5102A I2S DAC, TRS Type-A MIDI on
// Serial1, USB-C MIDI device, 3 pots + 2 buttons + 3 NeoPixels.
//
// Architecture: core 0 handles all housekeeping (USB MIDI, UART MIDI,
// pots, buttons, LEDs, Serial debug). Core 1 owns the audio engine
// and the I2S writer. The two cores communicate through the RP2350
// inter-core FIFO -- any command that touches the engine (note on,
// note off, preset load) is packed into a uint32 by core 0 and applied
// by core 1 between render blocks. This isolates the audio render
// from USB/NeoPixel jitter and is the only way to get clean audio at
// real-time rates on the RP2350.

#include <Arduino.h>
#include <I2S.h>
#include <dexed.h>
#include <hardware/clocks.h>
#include <pico/stdlib.h>

#include "pins.h"
#include "controls.h"
#include "leds.h"
#include "usb_midi.h"
#include "voices.h"

#define DBG(s) do { if (Serial) Serial.println(s); } while (0)

// ---------- audio config ----------
static constexpr uint32_t SAMPLE_RATE = DEXED_SAMPLE_RATE;
static constexpr uint16_t BLOCK_SIZE  = 64;   // matches Synth_Dexed's _N_

// ---------- inter-core command queue ----------
// One uint32 per command. Layout:
//   [31..28] cmd type (CmdType)
//   [27..24] reserved
//   [23..16] data2 (e.g. velocity)
//   [15..8]  data1 (e.g. note number or preset idx)
//   [7..0]   status byte (MIDI cmds) / 0 (other cmds)
enum CmdType : uint8_t {
    CMD_MIDI           = 0,
    CMD_LOAD_PRESET    = 1,
    CMD_FILTER_CUTOFF  = 2,  // pot 2 -> OBXd 4-pole LPF cutoff (0..127 -> 0.0..1.0)
};

static inline uint32_t pack_midi(uint8_t s, uint8_t d1, uint8_t d2) {
    return (uint32_t)s | ((uint32_t)d1 << 8) | ((uint32_t)d2 << 16)
         | ((uint32_t)CMD_MIDI << 28);
}
static inline uint32_t pack_preset(uint8_t idx) {
    return ((uint32_t)idx << 8) | ((uint32_t)CMD_LOAD_PRESET << 28);
}
static inline uint32_t pack_cutoff(uint8_t v) {
    return ((uint32_t)v << 8) | ((uint32_t)CMD_FILTER_CUTOFF << 28);
}

// Push from any core. Non-blocking -- if the FIFO is full, the command
// is dropped (USB MIDI flood case). For our 3-pot panel this is fine.
static inline void post_cmd(uint32_t cmd) {
    rp2040.fifo.push_nb(cmd);
}

// ---------- preset state (core 0 view) ----------
static uint8_t preset_idx_core0 = 0;

// ---------- panel callbacks (run on core 0) ----------

static void on_pot(uint8_t index, uint8_t value7) {
    if (index >= 3) return;
    uint8_t v = 127 - value7;  // pots are wired CW = lower 7-bit value

    switch (index) {
        case 0: {  // pot 1 -- preset scroll
            uint8_t new_idx = ((uint16_t)v * DEXED_PRESET_COUNT) / 128;
            if (new_idx >= DEXED_PRESET_COUNT) new_idx = DEXED_PRESET_COUNT - 1;
            if (new_idx != preset_idx_core0) {
                preset_idx_core0 = new_idx;
                post_cmd(pack_preset(new_idx));
                if (Serial) {
                    Serial.print("[preset] ");
                    Serial.print(new_idx);
                    Serial.print(": ");
                    Serial.println(DEXED_PRESET_NAMES[new_idx]);
                }
            }
            uint8_t hue = (new_idx * 53) & 0xFF;
            leds::set(leds::SLOT_STATUS, hue, 255 - hue, 80);
            break;
        }
        case 1: {  // pot 2 -- OBXd filter cutoff
            // Pot CW (v=127) -> cutoff = 1.0 (filter wide open, all
            // frequencies pass). Pot CCW (v=0) -> cutoff = 0.0 (heavily
            // damped). The conversion to float happens on core 1.
            post_cmd(pack_cutoff(v));
            leds::set(leds::SLOT_PATCH, 80, 255 - v * 2, v * 2);
            break;
        }
        case 2: {  // pot 3 -- master volume (CC 7)
            post_cmd(pack_midi(0xB0, 7, v));
            leds::set(leds::SLOT_MIDI, v * 2, 80, 200);
            break;
        }
    }
}

static void on_button(uint8_t index, bool pressed) {
    if (!pressed) return;
    if (index == 0) {  // SW1 -- next preset
        preset_idx_core0 = (preset_idx_core0 + 1) % DEXED_PRESET_COUNT;
        post_cmd(pack_preset(preset_idx_core0));
        leds::flash(leds::SLOT_PATCH, 60, 60, 255, 200);
    } else if (index == 1) {  // SW2 -- prev preset
        preset_idx_core0 = (preset_idx_core0 == 0)
            ? (DEXED_PRESET_COUNT - 1) : (preset_idx_core0 - 1);
        post_cmd(pack_preset(preset_idx_core0));
        leds::flash(leds::SLOT_PATCH, 255, 60, 60, 200);
    }
}

static void on_usb_midi(const uint8_t *data, uint8_t len) {
    if (len < 2) return;
    uint8_t s  = data[0];
    uint8_t d1 = data[1];
    uint8_t d2 = (len >= 3) ? data[2] : 0;
    post_cmd(pack_midi(s, d1, d2));
}

// ---------- engine adapter (used from core 1) ----------
namespace engine {

// Polyphony. The OBXd 4-pole filter adds noticeable per-sample cost
// (tanf/atanf in PluginFx). 4 voices was clean without the filter;
// with the filter active we may need to drop to 3 -- monitor.
static constexpr uint8_t MAX_VOICES = 4;

// Pot 2 -> filter cutoff. Live value stored here so we can re-apply it
// after preset changes (loadVoiceParameters doesn't touch the filter
// state but we still want a consistent UX).
//
// IMPORTANT: at the chosen sample rate, the OBXd filter's tanf() blows
// up well below the engine's nominal top (19 kHz) and propagates NaN
// through the filter state, killing audio. CUTOFF_MAX caps the
// normalised cutoff so the resulting frequency stays clear of Nyquist.
// At SAMPLE_RATE=32000, 0.85 caps the freq around ~10 kHz with margin.
static constexpr float CUTOFF_MAX = 0.85f;
static float current_cutoff = CUTOFF_MAX;
static Dexed *dexed = nullptr;

void begin(uint32_t sample_rate) {
    dexed = new Dexed(MAX_VOICES, sample_rate);
    dexed->setMonoMode(false);
    // OBXd 4-pole LPF now exposed on pot 2. Start wide open so it's
    // out of the way; pot will move it the moment the user touches it.
    dexed->setFilterCutoff(current_cutoff);
    dexed->setFilterResonance(0.0f);
    dexed->setGain(1.0f);
    dexed->activate();
}

// Pot 2 -> OBXd filter cutoff. 7-bit pot value mapped to 0..CUTOFF_MAX.
// The cap is essential: above ~0.9 the filter's internal tanf() blows
// up at 32 kHz sample rate and the audio engine emits NaN forever.
void set_filter_cutoff(uint8_t v7) {
    if (!dexed) return;
    current_cutoff = ((float)v7 / 127.0f) * CUTOFF_MAX;
    dexed->setFilterCutoff(current_cutoff);
}

void load_preset(uint8_t idx) {
    if (idx >= DEXED_PRESET_COUNT || !dexed) return;
    // Kill anything currently sustaining BEFORE swapping the voice.
    // Long-release patches (Cirrus has a 32s tail per the SysEx) would
    // otherwise keep ringing under the new patch's parameters.
    dexed->panic();
    dexed->loadVoiceParameters(const_cast<uint8_t*>(DEXED_PRESETS[idx]));
    dexed->doRefreshVoice();
    // Filter cutoff is on the engine (not the patch), so it survives
    // loadVoiceParameters automatically -- no re-apply needed here.
}

void midi_in(uint8_t s, uint8_t d1, uint8_t d2) {
    if (!dexed) return;
    switch (s & 0xF0) {
        case 0x90: if (d2 == 0) dexed->keyup(d1); else dexed->keydown(d1, d2); break;
        case 0x80: dexed->keyup(d1); break;
        case 0xB0:
            // Continuous controllers wired to the engine. CC 1 is the
            // panel pot 2 (and standard MIDI mod wheel). CC 7 is the
            // panel pot 3 (and standard MIDI channel volume).
            switch (d1) {
                case 1:   dexed->setModWheel(d2); break;
                case 7:   dexed->setGain((float)d2 / 127.0f); break;
                case 11:  dexed->setFootController(d2); break;
                case 64:  dexed->setSustain(d2 >= 64); break;
                case 123: dexed->panic(); break;
                default: break;
            }
            break;
        case 0xE0: {
            uint16_t bend = (uint16_t)d1 | ((uint16_t)d2 << 7);
            dexed->setPitchbend(bend);
            break;
        }
        default: break;
    }
}

// Render `frames` mono samples from the engine. Stereo packing is done
// in the I2S write path (one int32 per stereo frame) to avoid an extra
// memcpy.
void render_mono(int16_t *mono, uint16_t frames) {
    if (!dexed) {
        for (uint16_t i = 0; i < frames; ++i) mono[i] = 0;
        return;
    }
    dexed->getSamples(mono, frames);
}

}  // namespace engine

// ---------- setup / loop ----------

static constexpr int XIAO_USER_LED = 25;  // active-low

void setup() {
    pinMode(XIAO_USER_LED, OUTPUT);
    digitalWrite(XIAO_USER_LED, LOW);   // ON: setup() entered

    // Overclock BEFORE bringing up USB/I2S. Arduino-pico's default is
    // too slow for real-time FM rendering; AMY uses 250 MHz too.
    set_sys_clock_khz(250000, true);

    usb_midi::begin("xiao-dexed-synth");
    usb_midi::on_midi(on_usb_midi);
    Serial.begin(115200);
    DBG("[core0] usb + serial up");

    leds::begin();
    leds::set(leds::SLOT_STATUS, 255, 60,  0);   // amber
    leds::set(leds::SLOT_PATCH,  0,   255, 0);   // green
    leds::set(leds::SLOT_MIDI,   0,   60,  255); // blue
    leds::tick();
    DBG("[core0] leds up");

    controls::begin();
    controls::on_pot(on_pot);
    controls::on_button(on_button);
    DBG("[core0] controls up");

    // Hardware MIDI on Serial1 (GP0 TX / GP1 RX).
    Serial1.setTX(pins::MIDI_TX);
    Serial1.setRX(pins::MIDI_RX);
    Serial1.begin(31250);
    DBG("[core0] uart midi up");

    digitalWrite(XIAO_USER_LED, HIGH);  // OFF: core0 setup done
    DBG("[core0] setup done; waiting for core1 audio");
}

void loop() {
    usb_midi::poll();
    usb_midi::tick();

    // UART MIDI: drain bytes, batch complete 3-byte messages onto the
    // command FIFO.
    while (Serial1.available() >= 3) {
        uint8_t s = Serial1.read();
        if ((s & 0x80) == 0) continue;  // skip stray data byte
        uint8_t d1 = Serial1.read();
        uint8_t d2 = Serial1.read();
        post_cmd(pack_midi(s, d1, d2));
    }

    controls::tick();
    leds::tick();

    // Heartbeat on the onboard LED so we can see core0 hasn't stalled.
    static uint32_t last_blink = 0;
    static bool on = false;
    uint32_t now = millis();
    if (now - last_blink >= 250) {
        last_blink = now;
        on = !on;
        digitalWrite(XIAO_USER_LED, on ? LOW : HIGH);
    }
}

// ============================================================
// Core 1 -- audio engine + I2S writer. Nothing else runs here.
// ============================================================

static I2S i2s(OUTPUT);
static int16_t mono_buf[BLOCK_SIZE];

void setup1() {
    // arduino-pico guarantees setup() finished on core 0 before
    // setup1() runs on core 1, so the system clock and shared globals
    // are already in their final state.

    // Bring up the engine on core 1 -- this is the same core that will
    // call its methods from loop1, so we avoid any first-touch latency.
    engine::begin(SAMPLE_RATE);
    engine::load_preset(0);

    // I2S to the PCM5102A. Arduino-pico's PIO I2S requires LRCK = BCLK + 1.
    // setBuffers second arg is 32-bit WORDS per buffer. At 16-bit stereo,
    // 1 word = 1 stereo frame. Pico2Dexed (the working RP2350 Dexed port)
    // uses 3 buffers x 256 frames = ~17 ms cushion at 44.1 kHz. We use
    // 4 x 256 = 32 ms cushion at 32 kHz.
    i2s.setBCLK(pins::I2S_BCK);
    i2s.setDOUT(pins::I2S_DIN);
    i2s.setBitsPerSample(16);
    i2s.setBuffers(4, 256);
    i2s.begin(SAMPLE_RATE);
}

void loop1() {
    // Drain any pending commands from core 0 BEFORE rendering this
    // block. Applying notes/preset changes between blocks keeps the
    // engine state coherent within each render call.
    while (rp2040.fifo.available()) {
        uint32_t cmd = rp2040.fifo.pop();
        uint8_t type = (cmd >> 28) & 0xF;
        switch (type) {
            case CMD_MIDI:
                engine::midi_in((uint8_t)(cmd      ),
                                (uint8_t)(cmd >>  8),
                                (uint8_t)(cmd >> 16));
                break;
            case CMD_LOAD_PRESET:
                engine::load_preset((cmd >> 8) & 0xFF);
                break;
            case CMD_FILTER_CUTOFF:
                engine::set_filter_cutoff((cmd >> 8) & 0xFF);
                break;
            default:
                break;
        }
    }

    // Per-sample BLOCKING writes are the only safe way to drive
    // arduino-pico's I2S.h (see earlephilhower/arduino-pico discussion
    // #1491 -- the multi-byte non-blocking path has DMA-cycling
    // issues at audio rate). i2s.write(int32, true) blocks until the
    // sample is queued, giving perfect rate-pacing.
    engine::render_mono(mono_buf, BLOCK_SIZE);
    for (uint16_t i = 0; i < BLOCK_SIZE; ++i) {
        int16_t s = mono_buf[i];
        // 16-bit stereo: pack L (low half) and R (high half) into one
        // 32-bit I2S frame. Dexed is mono, so L == R.
        int32_t frame = (uint16_t)s | ((int32_t)(uint16_t)s << 16);
        i2s.write(frame, true);
    }
}
