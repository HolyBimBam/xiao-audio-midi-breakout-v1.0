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
#include "cirrus_patch.h"

// Print to Serial only when the host has opened the port. Adafruit's USB
// CDC blocks on a full TX FIFO, so unguarded prints during setup (before
// the host attaches) wedge core 0 forever.
#define DBG(s) do { if (Serial) Serial.println(s); } while (0)

// Boot pipeline -- AMY init is deferred a few loop() ticks past setup()
// (see advance_boot below). The control callbacks gate on boot_stage so
// they don't fire amy_add_event() before amy_start() has returned.
enum BootStage : uint8_t {
    BOOT_AMY_INIT     = 0,
    BOOT_STORE_CIRRUS = 1,
    BOOT_LOAD_PRESET  = 2,
    BOOT_PLAY_NOTE    = 3,
    BOOT_DONE         = 4,
};
static uint8_t boot_stage = BOOT_AMY_INIT;
static uint32_t boot_next_ms = 0;

// ---------- AMY interaction helpers ----------

// AMY's default_synths feature installs the Juno-ish synth on MIDI ch 1
// (patches 0..127), DX7 on ch 2 (patches 128..255), drums on ch 10.
// The panel drives ch 1.
static constexpr uint8_t PANEL_MIDI_CHANNEL = 1;  // 1..16

// MIDI CCs the Juno handler in lib/AMY/src/midi_mappings.c listens to:
// CC 70 -> filter cutoff, CC 71 -> resonance. CC 7 is global volume
// (handled in amy_midi.c). Note: CC 74 is NOT mapped by AMY, so it was
// silently dropped in the previous build.
static constexpr uint8_t CC_FILTER_CUTOFF    = 70;
static constexpr uint8_t CC_FILTER_RESONANCE = 71;
static constexpr uint8_t CC_VOLUME           = 7;

static const uint8_t POT_TO_CC[3] = {
    CC_FILTER_CUTOFF,
    CC_FILTER_RESONANCE,
    CC_VOLUME,
};

static void inject_midi3(uint8_t status, uint8_t d1, uint8_t d2) {
    uint8_t msg[3] = {status, d1, d2};
    amy_event_midi_message_received(msg, 3, /*sysex=*/0, /*time=*/0);
}

static void send_cc(uint8_t cc, uint8_t value7) {
    inject_midi3(0xB0 | ((PANEL_MIDI_CHANNEL - 1) & 0x0F), cc, value7 & 0x7F);
}

// ---------- preset table ----------

// Oscillator-level presets, sent as direct amy_event (no patch_number
// lookup -- AMY's built-in patch tables wedge the boot on this RP2350
// build, so we avoid them for now). One Cirrus slot is reserved; it
// currently falls back to sine until the patch-store path is fixed.
struct PresetCfg {
    const char* name;
    uint8_t  wave;
    uint8_t  oscs_per_voice;
    uint8_t  filter_type;     // FILTER_NONE / FILTER_LPF / ...
    float    filter_freq;     // base cutoff (overridden by pot 2)
    float    resonance;
    float    ratio;           // freq ratio for oscs (1.0 = unity)
    uint16_t patch_number;    // 0 = no patch (use osc-level cfg above)
    uint8_t  voices;          // polyphony
    bool     is_cirrus;       // store our embedded wire patch first
};

// Polyphony tuned per-preset for the RP2350 CPU/osc budget:
//   osc-level presets:   4 voices (cheap -- 1-2 oscs each)
//   DX7 builtin (6 ops): 3 voices is stable, 4 freezes
//   Cirrus (8 oscs):     2 voices is stable, 3 silently falls back to sine
static const PresetCfg PRESETS[] = {
    // name        wave       oscs filter        cutoff res  ratio  patch  vc cirrus
    {"Sine",       SINE,      1,   FILTER_NONE,   0.0f, 0.0f, 1.0f, 0,     4, false},
    {"Saw LP",     SAW_DOWN,  1,   FILTER_LPF,  600.0f, 2.0f, 1.0f, 0,     4, false},
    {"Pulse LP",   PULSE,     1,   FILTER_LPF, 1200.0f, 3.0f, 1.0f, 0,     4, false},
    {"Triangle",   TRIANGLE,  1,   FILTER_LPF, 2000.0f, 1.0f, 1.0f, 0,     4, false},
    {"Saw stack",  SAW_DOWN,  2,   FILTER_LPF,  800.0f, 1.5f, 2.0f, 0,     4, false},
    {"DX7 #128",   SINE,      1,   FILTER_NONE,   0.0f, 0.0f, 1.0f, 128,   3, false},
    {"Cirrus*",    SINE,      1,   FILTER_NONE,   0.0f, 0.0f, 1.0f, CIRRUS_PATCH_NUMBER, 2, true },
};
static constexpr uint8_t PRESET_COUNT = sizeof(PRESETS) / sizeof(PRESETS[0]);
static uint8_t preset_idx = 0;

// Live pot-2 cutoff override, in Hz. Updated as the user turns pot 2.
static float user_cutoff_hz = 800.0f;

// Has the Cirrus patch been stored as user-patch 1024 yet? We only do
// this once per power cycle. If it ever wedges, the user can power-cycle
// to recover (no flash persistence).
static bool cirrus_stored = false;

// Paint a slot, force the strip to refresh in-line. Declared here so
// install_preset can use it (the main definition lives near advance_boot).
static void paint(leds::Slot s, uint8_t r, uint8_t g, uint8_t b);

// Replace the synth on PANEL_MIDI_CHANNEL with the preset at idx. Called
// when pot 1 crosses into a new preset zone or when SW1/SW2 step.
static void install_preset(uint8_t idx) {
    if (idx >= PRESET_COUNT) return;
    preset_idx = idx;
    const PresetCfg& p = PRESETS[idx];

    // Cirrus needs its wire patch stored once before we can load it by
    // patch_number. Built-in DX7 patches (128..255) skip the store path.
    if (p.is_cirrus && !cirrus_stored) {
        paint(leds::SLOT_STATUS, 200, 200, 0);   // yellow
        DBG("[cirrus] store...");
        amy_add_message(CIRRUS_PATCH_STORE);
        DBG("[cirrus] store OK");
        cirrus_stored = true;
    }

    if (p.patch_number != 0) {
        // Patch-based preset (DX7 builtin or stored Cirrus).
        paint(leds::SLOT_STATUS, 200, 0, 200);   // magenta
        DBG("[preset] install via patch_number...");
        amy_event pe = amy_default_event();
        pe.synth = PANEL_MIDI_CHANNEL;
        pe.num_voices = p.voices;
        pe.patch_number = p.patch_number;
        amy_add_event(&pe);
        DBG("[preset] install OK");
        paint(leds::SLOT_STATUS, 0, 200, 200);   // cyan
        return;
    }

    amy_event e = amy_default_event();
    e.synth = PANEL_MIDI_CHANNEL;
    e.num_voices = p.voices;
    e.oscs_per_voice = p.oscs_per_voice;
    e.wave = p.wave;
    if (p.filter_type != FILTER_NONE) {
        e.filter_type = p.filter_type;
        e.filter_freq_coefs[COEF_CONST] = user_cutoff_hz;
        e.resonance = p.resonance;
    }
    amy_add_event(&e);
}

static void panel_all_notes_off() {
    // CC 123 on the panel channel
    send_cc(123, 0);
}

// Re-trigger the sustained C4 so the user immediately hears the new patch.
static void play_test_note();  // forward decl (defined below)
static void retrigger_test_note() {
    panel_all_notes_off();
    play_test_note();
}

// ---------- control callbacks ----------

// Pot 1: snap to a preset zone. Index = value / (128/PRESET_COUNT).
static void pot1_preset(uint8_t v) {
    uint8_t new_idx = ((uint16_t)v * PRESET_COUNT) / 128;
    if (new_idx >= PRESET_COUNT) new_idx = PRESET_COUNT - 1;
    if (new_idx != preset_idx) {
        install_preset(new_idx);
    }
    // LED 0 hue ramps with preset index so eye and ear stay in sync.
    uint8_t hue = (new_idx * 53) & 0xFF;
    leds::set(leds::SLOT_STATUS, hue, 255 - hue, 80);
}

// Pot 2: filter cutoff in Hz, log-mapped 65 Hz .. ~12 kHz. Sends an
// amy_event with just filter_freq_coefs[COEF_CONST] set (other params
// stay AMY_UNSET so they aren't touched).
static void pot2_cutoff(uint8_t v) {
    // exp2(0.0938 * 127) ~ 4900 too low; bump to 0.112 ~ 12kHz top.
    user_cutoff_hz = 65.0f * exp2f(0.066f * (float)v);  // 65..~6500 Hz
    if (PRESETS[preset_idx].filter_type == FILTER_NONE) return;
    amy_event e = amy_default_event();
    e.synth = PANEL_MIDI_CHANNEL;
    e.filter_freq_coefs[COEF_CONST] = user_cutoff_hz;
    amy_add_event(&e);
    leds::set(leds::SLOT_PATCH, 80, 255 - (v * 2), v * 2);
}

// Pot 3: volume via CC 7 (handled by amy_received_control_change).
static void pot3_volume(uint8_t v) {
    send_cc(CC_VOLUME, v);
    leds::set(leds::SLOT_MIDI, v * 2, 80, 200);
}

static void on_pot(uint8_t index, uint8_t value7) {
    if (index >= 3) return;
    // Ignore the first read each pot emits during early boot -- AMY
    // isn't initialised yet and install_preset()/amy_add_event() would
    // run against an uninitialised audio engine (last time this happened
    // it left Cirrus permanently silent). advance_boot() calls
    // controls::resync() once BOOT_DONE so the real pot positions are
    // applied at the right time.
    if (boot_stage != BOOT_DONE) return;

    // Pots are wired so CW = lower 7-bit value; user expects CW = bigger.
    uint8_t v = 127 - value7;

    switch (index) {
        case 0: pot1_preset(v); break;
        case 1: pot2_cutoff(v); break;
        case 2: pot3_volume(v); break;
    }

    if (Serial) {
        Serial.print("[pot] ");
        Serial.print(index);
        Serial.print(" -> ");
        Serial.println(v);
    }
}

static void on_button(uint8_t index, bool pressed) {
    if (Serial) {
        Serial.print("[btn] ");
        Serial.print(index);
        Serial.println(pressed ? " press" : " release");
    }
    if (!pressed) return;  // act on press edge only
    switch (index) {
        case 0: {  // SW1 -- next preset
            uint8_t next = (preset_idx + 1) % PRESET_COUNT;
            install_preset(next);
            if (Serial) {
                Serial.print("[preset] +> idx=");
                Serial.print(preset_idx);
                Serial.print(" name=");
                Serial.println(PRESETS[preset_idx].name);
            }
            leds::flash(leds::SLOT_PATCH, 60, 60, 255, 250);
            break;
        }
        case 1: {  // SW2 -- previous preset
            uint8_t prev = (preset_idx == 0) ? (PRESET_COUNT - 1) : (preset_idx - 1);
            install_preset(prev);
            if (Serial) {
                Serial.print("[preset] <- idx=");
                Serial.print(preset_idx);
                Serial.print(" name=");
                Serial.println(PRESETS[preset_idx].name);
            }
            leds::flash(leds::SLOT_PATCH, 255, 60, 60, 250);
            break;
        }
    }
}

// ---------- AMY config ----------

static void start_amy() {
    amy_config_t cfg = amy_default_config();

    // default_synths + startup_bleep both off: enabling them wedged the
    // device after a "long digital bleep" (audio buffer drain + DC latch
    // suggests core/loop stall during default_synths' setup of three
    // synths). We install Cirrus by hand below, which gives the panel a
    // sound to play without needing the Juno/DX7/drum bring-up.
    cfg.features.startup_bleep  = 0;
    cfg.features.default_synths = 0;
    cfg.features.audio_in       = 0;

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

// Send a short audition note (~800 ms) on the panel channel. A pending
// note-off is tracked in pending_note_off_ms and dispatched from loop()
// so the note doesn't sustain forever after a preset change.
static constexpr uint16_t TEST_NOTE_LEN_MS = 800;
static constexpr uint8_t  TEST_NOTE = 60;  // C4
static uint32_t pending_note_off_ms = 0;

static void play_test_note() {
    uint8_t note_on[3] = {
        (uint8_t)(0x90 | ((PANEL_MIDI_CHANNEL - 1) & 0x0F)),
        TEST_NOTE,
        100,   // velocity
    };
    amy_event_midi_message_received(note_on, 3, 0, 0);
    pending_note_off_ms = millis() + TEST_NOTE_LEN_MS;
}

// Send the scheduled note-off if its deadline has passed. Called from
// loop().
static void service_test_note() {
    if (pending_note_off_ms == 0) return;
    if ((int32_t)(millis() - pending_note_off_ms) < 0) return;
    uint8_t note_off[3] = {
        (uint8_t)(0x80 | ((PANEL_MIDI_CHANNEL - 1) & 0x0F)),
        TEST_NOTE,
        0,
    };
    amy_event_midi_message_received(note_off, 3, 0, 0);
    pending_note_off_ms = 0;
}

// ---------- Arduino entry points ----------

// On Xiao RP2350 the user LED is GP25 (active-low).
static constexpr int XIAO_USER_LED = 25;

void setup() {
    pinMode(XIAO_USER_LED, OUTPUT);
    digitalWrite(XIAO_USER_LED, LOW);   // ON: entered setup()

    usb_midi::begin();
    Serial.begin(115200);
    DBG("[boot] usb_midi + serial up");

    // LEDs FIRST so we always see a boot signature even if AMY hangs.
    leds::begin();
    leds::set(leds::SLOT_STATUS, 255, 60,  0);   // amber
    leds::set(leds::SLOT_PATCH,  0,   255, 0);   // green
    leds::set(leds::SLOT_MIDI,   0,   60,  255); // blue
    leds::tick();                                 // flush immediately
    DBG("[boot] leds up");

    controls::begin();
    controls::on_pot(on_pot);
    controls::on_button(on_button);
    DBG("[boot] controls up");

    digitalWrite(XIAO_USER_LED, HIGH);  // OFF: setup() ready, AMY pending
    boot_stage = BOOT_AMY_INIT;
    boot_next_ms = millis() + 100;  // tiny breath before kicking AMY
    DBG("[boot] setup() done; deferred AMY init");
}

// Each stage paints a NeoPixel BEFORE entering the risky call (yellow =
// in-progress) and AFTER returning (green = OK). leds::tick() is called
// in-line so colours update even if the next call hangs. If the device
// freezes, the LED state shows which stage was running. Cyan = done.
//
// LED 0 (STATUS) -> amy_start
// LED 1 (PATCH)  -> install synth (simple sine for now; Cirrus to come)
// LED 2 (MIDI)   -> play test note
//
//   amber/green/blue   = boot signature (setup() only)
//   yellow             = stage in progress  -> if stuck here, this call hung
//   green              = stage OK
//   cyan (all 3)       = setup fully done
static void paint(leds::Slot s, uint8_t r, uint8_t g, uint8_t b) {
    leds::set(s, r, g, b);
    leds::tick();
}

static void advance_boot() {
    if (boot_stage == BOOT_DONE) return;
    if ((int32_t)(millis() - boot_next_ms) < 0) return;
    switch (boot_stage) {
        case BOOT_AMY_INIT:
            paint(leds::SLOT_STATUS, 200, 200, 0);   // yellow
            DBG("[boot] amy_start...");
            start_amy();
            DBG("[boot] amy_start OK");
            paint(leds::SLOT_STATUS, 0, 200, 0);     // green
            boot_stage = BOOT_STORE_CIRRUS;
            boot_next_ms = millis() + 200;
            break;
        case BOOT_STORE_CIRRUS:
            // Cirrus's patch-store path still wedges; for now we just
            // install the boot preset (PRESETS[0] = Sine). Pot 1 or SW1
            // will scroll to the other presets at runtime.
            paint(leds::SLOT_PATCH, 200, 200, 0);    // yellow
            DBG("[boot] install boot preset...");
            install_preset(0);
            DBG("[boot] install preset OK");
            paint(leds::SLOT_PATCH, 0, 200, 0);      // green
            boot_stage = BOOT_PLAY_NOTE;             // skip LOAD_PRESET
            boot_next_ms = millis() + 200;
            break;
        case BOOT_LOAD_PRESET:
            // (unused in this build; left for future Cirrus path)
            boot_stage = BOOT_PLAY_NOTE;
            break;
        case BOOT_PLAY_NOTE:
            paint(leds::SLOT_MIDI, 200, 200, 0);     // yellow
            DBG("[boot] play sustained C4");
            play_test_note();
            paint(leds::SLOT_MIDI, 0, 200, 0);       // green
            // Setup done. Mark BOOT_DONE BEFORE the resync so the
            // gated on_pot callbacks actually apply the pot positions.
            boot_stage = BOOT_DONE;
            DBG("[boot] resync pots -> apply current positions");
            controls::resync();
            // Boot complete -- paint all three slots cyan briefly.
            paint(leds::SLOT_STATUS, 0, 200, 200);
            paint(leds::SLOT_PATCH,  0, 200, 200);
            paint(leds::SLOT_MIDI,   0, 200, 200);
            digitalWrite(XIAO_USER_LED, LOW);
            break;
        default:
            break;
    }
}

static uint32_t last_hb_ms = 0;
static uint32_t loop_count = 0;
static uint32_t total_usb_msgs = 0;

// Direct raw-GPIO sample of SW1/SW2 so we can confirm the pin sees ANY
// voltage change, independent of debounce / callbacks. If the LED hue
// doesn't change when you press the button, the GPIO isn't seeing an
// edge -- check wiring / pull direction.
static void debug_raw_buttons() {
    bool sw1 = digitalRead(pins::SW1) == LOW;   // INPUT_PULLUP -> press = LOW
    bool sw2 = digitalRead(pins::SW2) == LOW;
    static bool prev1 = false, prev2 = false;
    if (sw1 != prev1) {
        prev1 = sw1;
        // Magenta on press, amber on release (revert to status base).
        leds::set(leds::SLOT_STATUS, sw1 ? 255 : 255, sw1 ? 0  : 60, sw1 ? 255 : 0);
        if (Serial) { Serial.print("[raw sw1] "); Serial.println(sw1 ? "DOWN" : "UP"); }
    }
    if (sw2 != prev2) {
        prev2 = sw2;
        leds::set(leds::SLOT_MIDI, sw2 ? 255 : 0, sw2 ? 0 : 60, sw2 ? 255 : 255);
        if (Serial) { Serial.print("[raw sw2] "); Serial.println(sw2 ? "DOWN" : "UP"); }
    }
}

void loop() {
    usb_midi::poll();
    if (boot_stage >= BOOT_STORE_CIRRUS) {
        // amy_update() is only safe once amy_start() has run.
        amy_update();
    }
    advance_boot();
    service_test_note();
    debug_raw_buttons();

    unsigned usb_msgs = usb_midi::tick();
    if (usb_msgs) {
        total_usb_msgs += usb_msgs;
        if (Serial) {
            Serial.print("[usb-midi] got ");
            Serial.print(usb_msgs);
            Serial.print(" msg(s), total=");
            Serial.println(total_usb_msgs);
        }
    }

    // Heartbeat blink on the Xiao's onboard user LED so we can see loop()
    // is running even without the breakout NeoPixels.
    static uint32_t led_last_ms = 0;
    static bool led_on = false;
    uint32_t now0 = millis();
    if (now0 - led_last_ms >= 250) {
        led_last_ms = now0;
        led_on = !led_on;
        digitalWrite(XIAO_USER_LED, led_on ? LOW : HIGH);  // active-low
    }

    controls::tick();
    leds::tick();

    ++loop_count;
    uint32_t now = millis();
    if (now - last_hb_ms >= 1000 && Serial) {
        last_hb_ms = now;
        // Raw SW1/SW2 reads exposed every heartbeat: with INPUT_PULLUP
        // an unpressed button reads 1, pressed reads 0. If both stay at
        // 1 while you press, the GPIO isn't seeing the switch -> wiring.
        Serial.print("[hb] t=");
        Serial.print(now);
        Serial.print("ms loops/s=");
        Serial.print(loop_count);
        Serial.print(" mounted=");
        Serial.print(usb_midi::mounted() ? 1 : 0);
        Serial.print(" sw1=");
        Serial.print(digitalRead(pins::SW1));
        Serial.print(" sw2=");
        Serial.print(digitalRead(pins::SW2));
        Serial.print(" preset=");
        Serial.print(preset_idx);
        Serial.print('/');
        Serial.print(PRESETS[preset_idx].name);
        Serial.print(" boot=");
        Serial.print(boot_stage);
        Serial.print(" usb_msgs=");
        Serial.println(total_usb_msgs);
        loop_count = 0;
    }
}
