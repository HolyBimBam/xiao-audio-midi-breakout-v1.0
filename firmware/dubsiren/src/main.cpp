// xiao-dubsiren -- dub siren with tape echo for the Xiao RP2350 +
// audio/MIDI breakout. Port of the Pink DubCat siren (6 pots, 3 buttons)
// to this board's 3 pots + 2 buttons.
//
// Controls
//   POT 1   PITCH   base pitch 40 Hz ... 2.5 kHz (exponential)
//   POT 2   WOBBLE  LFO rate 0.1 ... 25 Hz (depth grows with rate)
//   POT 3   DUB     echo amount + feedback, 0 ... 115 % (above 100 % it
//                   runs away, soft-clipped tape style)
//   SW1     SIREN   hold to sound, release = pitch dive while the tail fades
//   SW2     PRESET  tap = next preset (wave + LFO shape)
//                   hold + turn a pot = second layer:
//                     POT 1  ECHO TIME  30 ms ... 1.5 s (MIDI clock: 1/32 ... 1/2)
//                     POT 2  TONE       echo loop filter: left darker, right thinner
//                     POT 3  VOLUME
//
// After switching layers a pot only takes over its parameter once it is
// moved, so the values of the other layer stay where they were.
//
// USB audio: the board is also a stereo 48 kHz USB input device that
// carries the same signal as the DAC.
//
// MIDI in (TRS-A or USB-MIDI, any channel): note on/off plays the siren at
// the note pitch, velocity = level; CC 20-25 = PITCH WOBBLE TIME DUB TONE
// VOLUME; program change = preset; MIDI clock syncs the echo time.
//
// Architecture: core 0 handles housekeeping (USB MIDI, UART MIDI, pots,
// buttons, LEDs). Core 1 owns the DSP and the I2S writer. The cores share
// a handful of volatile 32-bit values (atomic on the RP2350), no queue.

#include <Arduino.h>
#include <Adafruit_TinyUSB.h>
#include <I2S.h>
#include <math.h>

#include "pins.h"
#include "leds.h"
#include "usb_midi.h"
#include "usb_audio.h"

#define DBG(s) do { if (Serial) Serial.println(s); } while (0)

// ---------- audio config ----------
static constexpr float SR = 48000.0f;
static constexpr int BLOCK = 64;
static constexpr int DELAY_MAX = 76800;  // 1.6 s per channel, int16
// Echo repeats alternate left/right. Set false for a mono echo if the
// output is wired mono (tip only).
static constexpr bool PING_PONG = true;

// ---------- presets: oscillator + LFO shape ----------
enum Wave { W_SQUARE, W_SAW, W_SINE, W_TRI, W_MEOW };
enum Lfo { L_TRI, L_SAW_DOWN, L_SQUARE, L_SAW_UP, L_SINE, L_RANDOM };
struct Preset {
    const char *name;
    Wave wave;
    Lfo lfo;
    float depth;
    uint8_t r, g, b;  // LED colour
};
static const Preset PRESETS[] = {
    {"classic siren", W_SQUARE, L_TRI,      1.0f, 255,  40, 120},
    {"laser",         W_SAW,    L_SAW_DOWN, 1.4f, 255,  30,   0},
    {"two-tone",      W_SINE,   L_SQUARE,   0.8f, 255, 160,   0},
    {"whoop",         W_TRI,    L_SAW_UP,   1.2f,  40, 255,   0},
    {"meow",          W_MEOW,   L_SINE,     0.6f,   0, 255, 160},
    {"chatter",       W_SQUARE, L_RANDOM,   1.0f,   0, 120, 255},
    {"bomb",          W_SINE,   L_SAW_DOWN, 2.0f,  90,   0, 255},
    {"buzz alarm",    W_SAW,    L_SQUARE,   0.9f, 255, 255, 255},
};
static constexpr int NPRESETS = sizeof(PRESETS) / sizeof(PRESETS[0]);

// ---------- shared state ----------
enum Param { P_PITCH, P_WOBBLE, P_TIME, P_DUB, P_TONE, P_VOL, NPARAMS };

// core 0 -> core 1
static volatile float param[NPARAMS] = {0.5f, 0.4f, 0.59f, 0.3f, 0.5f, 0.8f};
static volatile int preset = 0;
static volatile bool sirenButton = false;
static volatile int midiNote = -1;
static volatile float midiLevel = 1.0f;
static volatile float clockPeriodUs = 0;  // smoothed, 24 ppqn
static volatile uint32_t clockSeenMs = 0;
// core 1 -> core 0 (LEDs)
static volatile float lfoView = 0;
static volatile float echoTimeView = 0.3f;
static volatile bool gateView = false;

// ============================================================
// Core 0 -- MIDI, pots, buttons, LEDs
// ============================================================

static void set_preset(int idx) {
    preset = idx;
    if (Serial) {
        Serial.print("[preset] ");
        Serial.print(idx);
        Serial.print(": ");
        Serial.println(PRESETS[idx].name);
    }
}

// ---------- MIDI ----------
static uint32_t lastClockUs = 0;

static void midi_realtime(uint8_t b) {
    if (b != 0xF8) return;
    uint32_t now = micros();
    uint32_t dt = now - lastClockUs;
    lastClockUs = now;
    if (dt > 5000 && dt < 100000) {
        float p = clockPeriodUs;
        clockPeriodUs = p == 0 ? (float)dt : p * 0.9f + dt * 0.1f;
    }
    clockSeenMs = millis();
}

static void midi_message(uint8_t st, uint8_t d1, uint8_t d2) {
    uint8_t type = st & 0xF0;
    if (type == 0x90 && d2 > 0) {
        midiLevel = 0.3f + 0.7f * d2 / 127.0f;
        midiNote = d1;
    } else if (type == 0x80 || (type == 0x90 && d2 == 0)) {
        if (d1 == midiNote) midiNote = -1;
    } else if (type == 0xB0 && d1 >= 20 && d1 < 20 + NPARAMS) {
        // CC order follows the DubCat knob row, not the Param enum
        static const Param CC_MAP[NPARAMS] = {P_PITCH, P_WOBBLE, P_TIME, P_DUB, P_TONE, P_VOL};
        param[CC_MAP[d1 - 20]] = d2 / 127.0f;
    } else if (type == 0xB0 && d1 == 123) {
        midiNote = -1;
    } else if (type == 0xC0) {
        set_preset(d1 % NPRESETS);
    }
}

static void on_usb_midi(const uint8_t *data, uint8_t len) {
    if (len == 1) { midi_realtime(data[0]); return; }
    midi_message(data[0], data[1], len >= 3 ? data[2] : 0);
}

// UART MIDI byte parser (running status, realtime interleaved)
static void uart_midi_byte(uint8_t b) {
    static uint8_t status = 0, data[2];
    static int count = 0;
    if (b >= 0xF8) { midi_realtime(b); return; }
    if (b & 0x80) { status = b < 0xF0 ? b : 0; count = 0; return; }
    if (!status) return;
    data[count++] = b;
    uint8_t type = status & 0xF0;
    int need = (type == 0xC0 || type == 0xD0) ? 1 : 2;
    if (count >= need) {
        midi_message(status, data[0], need > 1 ? data[1] : 0);
        count = 0;
    }
}

// ---------- pots + buttons ----------
static constexpr int POT_PINS[3] = {pins::POT1, pins::POT2, pins::POT3};
static const Param LAYER[2][3] = {
    {P_PITCH, P_WOBBLE, P_DUB},
    {P_TIME, P_TONE, P_VOL},
};
// A pot has to travel this far after a layer switch before it takes over.
static constexpr float CATCH_TRAVEL = 0.03f;
// Pot travel that counts as "being turned" (above ADC noise and drift).
static constexpr float POT_STEP = 0.004f;
static constexpr uint32_t POT_HOLD_MS = 300;
static constexpr uint32_t BTN_DEBOUNCE_MS = 5;

static float potPos[3];
static float potLatch[3];
static float potAnchor[3] = {-1.0f, -1.0f, -1.0f};  // position at the last detected move; -1 forces one
static uint32_t potActiveUntil[3];
static bool potCaught[3] = {true, true, true};  // layer 0 follows the pots from boot
static bool potSeeded = false;
static bool shift = false;       // SW2 held
static bool shiftUsed = false;   // a pot moved while SW2 was held

struct Button {
    int pin;
    bool stable, raw;
    uint32_t edgeMs;
};
static Button btnSiren = {pins::SW1, false, false, 0};
static Button btnPreset = {pins::SW2, false, false, 0};

// Returns true when the debounced state changed.
static bool button_tick(Button &b, uint32_t now) {
    bool raw = digitalRead(b.pin) == LOW;
    if (raw != b.raw) { b.raw = raw; b.edgeMs = now; }
    if (raw != b.stable && now - b.edgeMs >= BTN_DEBOUNCE_MS) {
        b.stable = raw;
        return true;
    }
    return false;
}

static void set_layer(bool s) {
    shift = s;
    for (int i = 0; i < 3; i++) {
        potCaught[i] = false;
        potLatch[i] = potPos[i];
    }
}

static void controls_tick() {
    uint32_t now = millis();

    for (int i = 0; i < 3; i++) {
        // pots are wired CW = lower reading; a little dead travel at both ends
        float v = 1.0f - analogRead(POT_PINS[i]) / 4095.0f;
        v = constrain((v - 0.01f) / 0.98f, 0.0f, 1.0f);
        if (!potSeeded) potPos[i] = v;
        else potPos[i] += (v - potPos[i]) * 0.08f;
        if (!potCaught[i] && fabsf(potPos[i] - potLatch[i]) > CATCH_TRAVEL) {
            potCaught[i] = true;
            potAnchor[i] = -1.0f;
            if (shift) shiftUsed = true;
        }
        // Only a pot that is being turned writes, so a MIDI CC value holds
        // until the pot is touched again. While it moves it is followed
        // continuously (no steps), then it lets go after POT_HOLD_MS.
        if (potCaught[i] && fabsf(potPos[i] - potAnchor[i]) > POT_STEP) {
            potAnchor[i] = potPos[i];
            potActiveUntil[i] = now + POT_HOLD_MS;
        }
        if (potCaught[i] && (int32_t)(potActiveUntil[i] - now) > 0)
            param[LAYER[shift][i]] = potPos[i];
    }
    potSeeded = true;

    if (button_tick(btnSiren, now)) sirenButton = btnSiren.stable;

    if (button_tick(btnPreset, now)) {
        if (btnPreset.stable) {
            shiftUsed = false;
            set_layer(true);
        } else {
            set_layer(false);
            // a plain tap steps the preset; a hold that moved a pot does not
            if (!shiftUsed) set_preset((preset + 1) % NPRESETS);
        }
    }
}

static void leds_update() {
    const Preset &p = PRESETS[preset];
    if (shift) leds::set(leds::SLOT_PRESET, 255, 255, 255);
    else leds::set(leds::SLOT_PRESET, p.r, p.g, p.b);

    // wobble: LFO as brightness in the preset colour while the siren sounds
    float w = gateView ? 0.08f + 0.92f * (0.5f + 0.5f * lfoView) : 0.0f;
    leds::set(leds::SLOT_WOBBLE, (uint8_t)(p.r * w), (uint8_t)(p.g * w), (uint8_t)(p.b * w));

    // echo tempo blink
    float t = echoTimeView;
    bool beat = t > 0.0f && fmodf(millis() * 0.001f, t) < 0.04f;
    leds::set(leds::SLOT_ECHO, 0, beat ? 60 : 0, beat ? 255 : 0);
}

void setup() {
    usb_midi::begin("xiao-dubsiren");
    usb_midi::on_midi(on_usb_midi);
    usb_audio::begin("xiao-dubsiren");
    // The core may have enumerated as CDC-only before setup(); reconnect so
    // the host sees the MIDI and audio interfaces too.
    if (TinyUSBDevice.mounted()) {
        TinyUSBDevice.detach();
        delay(10);
        TinyUSBDevice.attach();
    }
    Serial.begin(115200);

    leds::begin();
    leds_update();
    leds::tick();

    analogReadResolution(12);
    pinMode(pins::SW1, INPUT_PULLUP);
    pinMode(pins::SW2, INPUT_PULLUP);

    // Hardware MIDI on Serial1 (GP0 TX / GP1 RX).
    Serial1.setTX(pins::MIDI_TX);
    Serial1.setRX(pins::MIDI_RX);
    Serial1.begin(31250);
    DBG("[core0] xiao-dubsiren " XIAO_DUBSIREN_FW_VERSION " ready");
}

void loop() {
    usb_midi::poll();
    usb_midi::tick();
    while (Serial1.available()) uart_midi_byte(Serial1.read());

    static uint32_t lastControlsMs = 0, lastLedsMs = 0;
    uint32_t now = millis();
    if (now != lastControlsMs) {  // 1 kHz
        lastControlsMs = now;
        controls_tick();
    }
    // Heartbeat with the raw button pins (1 = idle, 0 = pressed). Buttons
    // that never read 0 are missing the GND bodge, see repo-root CLAUDE.md.
    static uint32_t lastBeatMs = 0;
    if (now - lastBeatMs >= 1000 && Serial) {
        lastBeatMs = now;
        Serial.printf("[hb] sw1=%d sw2=%d pots=%.2f %.2f %.2f preset=%d\n",
                      digitalRead(pins::SW1), digitalRead(pins::SW2),
                      potPos[0], potPos[1], potPos[2], (int)preset);
    }
    if (now - lastLedsMs >= 20) {
        lastLedsMs = now;
        leds_update();
        leds::tick();
    }
}

// ============================================================
// Core 1 -- DSP + I2S writer. Nothing else runs here.
// ============================================================

static I2S i2s(OUTPUT);
static int16_t dl[DELAY_MAX], dr[DELAY_MAX];  // echo buffers
static int dpos = 0;
static float knob[NPARAMS];        // smoothed copy of param[]
static float oscPhase = 0, lfoPhase = 0, lfoHold = 0, lfoOut = 0;
static float env = 0, dive = 0;    // amplitude envelope, release pitch dive (octaves)
static bool gate = false;
static float gateLevel = 1.0f;
static float echoTime = 0.3f;      // seconds, smoothed (tape-style glide on changes)
static float wowPhase = 0;
static float loopLpL = 0, loopLpR = 0, loopHpL = 0, loopHpR = 0;
static float svfLow = 0, svfBand = 0;  // meow formant filter
static float dcL = 0, dcR = 0;
static uint32_t rng = 22222;

static inline float frand() {
    rng = rng * 1664525u + 1013904223u;
    return (rng >> 8) * (1.0f / 16777216.0f);
}

static inline float softclip(float x) {
    // cheap tanh-ish saturation for the tape loop
    if (x > 1.5f) return 1.0f;
    if (x < -1.5f) return -1.0f;
    return x - (4.0f / 27.0f) * x * x * x;
}

static inline float poly_blep(float t, float dt) {
    if (t < dt) { t /= dt; return t + t - t * t - 1.0f; }
    if (t > 1.0f - dt) { t = (t - 1.0f) / dt; return t * t + t + t + 1.0f; }
    return 0.0f;
}

void setup1() {
    for (int i = 0; i < NPARAMS; i++) knob[i] = param[i];

    // I2S to the PCM5102A. Arduino-pico's PIO I2S requires LRCK = BCLK + 1.
    // Same buffer setup as the Dexed firmware: 4 x 256 frames.
    i2s.setBCLK(pins::I2S_BCK);
    i2s.setDOUT(pins::I2S_DIN);
    i2s.setBitsPerSample(16);
    i2s.setBuffers(4, 256);
    i2s.begin((long)SR);
}

void loop1() {
    const Preset &pr = PRESETS[preset];
    int note = midiNote;
    bool button = sirenButton;
    bool siren = button || note >= 0;
    if (siren && !gate) dive = 0;
    gate = siren;
    if (siren) gateLevel = note >= 0 ? (float)midiLevel : 1.0f;

    // block-rate parameters; the smoothing turns pot noise and CC steps into glides
    for (int i = 0; i < NPARAMS; i++) knob[i] += (param[i] - knob[i]) * 0.2f;
    float baseHz = note >= 0 ? 440.0f * powf(2.0f, (note - 69) / 12.0f)
                             : 40.0f * powf(2.0f, knob[P_PITCH] * 6.0f);
    float lfoHz = 0.1f * powf(250.0f, knob[P_WOBBLE]);
    float depth = pr.depth * (0.3f + 0.9f * knob[P_WOBBLE]);  // octaves of sweep
    float fb = knob[P_DUB] * 1.15f;
    // first quarter of the DUB pot fades the echo in, so fully left is dry
    float send = knob[P_DUB] < 0.25f ? knob[P_DUB] * 4.0f : 1.0f;
    float tone = knob[P_TONE];
    float vol = knob[P_VOL] * knob[P_VOL];

    float target;
    float period = clockPeriodUs;
    bool synced = period > 0 && millis() - clockSeenMs < 1000;
    if (synced) {
        static const float div[] = {0.125f, 0.1875f, 0.25f, 0.375f, 0.5f, 0.75f, 1.0f, 1.5f, 2.0f};
        int i = (int)(knob[P_TIME] * 8.99f);
        target = period * 24.0f * div[i] * 1e-6f;  // quarter note * division
    } else {
        target = 0.03f * powf(50.0f, knob[P_TIME]);
    }
    if (target > 1.55f) target = 1.55f;

    // loop filter: one pole LP below centre, HP above
    float lpC = tone < 0.5f ? 0.02f + 0.98f * powf(tone * 2.0f, 2.0f) : 1.0f;
    float hpC = tone > 0.5f ? 0.0005f + 0.2f * powf((tone - 0.5f) * 2.0f, 2.0f) : 0.0005f;

    for (int n = 0; n < BLOCK; n++) {
        // LFO
        lfoPhase += lfoHz / SR;
        if (lfoPhase >= 1.0f) { lfoPhase -= 1.0f; lfoHold = frand() * 2.0f - 1.0f; }
        switch (pr.lfo) {
            case L_TRI: lfoOut = 1.0f - 4.0f * fabsf(lfoPhase - 0.5f); break;
            case L_SAW_DOWN: lfoOut = 1.0f - 2.0f * lfoPhase; break;
            case L_SAW_UP: lfoOut = 2.0f * lfoPhase - 1.0f; break;
            case L_SQUARE: lfoOut = lfoPhase < 0.5f ? 1.0f : -1.0f; break;
            case L_SINE: lfoOut = sinf(2.0f * PI * lfoPhase); break;
            case L_RANDOM: lfoOut = lfoHold; break;
        }

        // envelope: 4 ms attack, ~350 ms release with a pitch dive
        if (gate) env += (gateLevel - env) * 0.006f;
        else { env *= 0.99994f; dive += 0.00004f; }

        float hz = baseHz * exp2f(lfoOut * depth * 0.5f - dive);
        float dt = hz / SR;
        if (dt > 0.45f) dt = 0.45f;
        oscPhase += dt;
        if (oscPhase >= 1.0f) oscPhase -= 1.0f;

        float s;
        switch (pr.wave) {
            case W_SQUARE: {
                s = oscPhase < 0.5f ? 1.0f : -1.0f;
                s += poly_blep(oscPhase, dt);
                float t2 = oscPhase + 0.5f; if (t2 >= 1.0f) t2 -= 1.0f;
                s -= poly_blep(t2, dt);
                s *= 0.6f;
                break;
            }
            case W_SAW: s = (2.0f * oscPhase - 1.0f - poly_blep(oscPhase, dt)) * 0.6f; break;
            case W_SINE: s = sinf(2.0f * PI * oscPhase); break;
            case W_TRI: s = 1.0f - 4.0f * fabsf(oscPhase - 0.5f); break;
            case W_MEOW: default: {
                // saw through a resonant band-pass whose centre follows the LFO: m -> e -> o -> w
                float saw = 2.0f * oscPhase - 1.0f - poly_blep(oscPhase, dt);
                float fc = 500.0f + 1800.0f * (0.5f + 0.5f * lfoOut);
                float f = 2.0f * sinf(PI * fc / SR);
                float q = 0.18f;
                svfLow += f * svfBand;
                float high = saw - svfLow - q * svfBand;
                svfBand += f * high;
                s = svfBand * 0.8f;
                break;
            }
        }
        float dry = s * env * 0.5f;

        // tape echo: smoothed delay time (glides = pitch bends), slow wow
        echoTime += (target - echoTime) * 0.00008f;
        wowPhase += 0.6f / SR;
        if (wowPhase >= 1.0f) wowPhase -= 1.0f;
        float dsamp = echoTime * SR * (1.0f + 0.0025f * sinf(2.0f * PI * wowPhase));
        float rp = dpos - dsamp;
        if (rp < 0) rp += DELAY_MAX;
        int i0 = (int)rp;
        float fr = rp - i0;
        int i1 = i0 + 1 >= DELAY_MAX ? 0 : i0 + 1;
        float tapL = (dl[i0] + (dl[i1] - dl[i0]) * fr) * (1.0f / 32767.0f);
        float tapR = (dr[i0] + (dr[i1] - dr[i0]) * fr) * (1.0f / 32767.0f);

        // ping-pong: dry enters left, each repeat crosses over
        loopLpL += ((PING_PONG ? tapR : tapL) * fb - loopLpL) * lpC;
        loopLpR += ((PING_PONG ? tapL : tapR) * fb - loopLpR) * lpC;
        loopHpL += (loopLpL - loopHpL) * hpC;
        loopHpR += (loopLpR - loopHpR) * hpC;
        float in = dry * send;
        dl[dpos] = (int16_t)(softclip(in + loopLpL - loopHpL) * 32767.0f);
        dr[dpos] = (int16_t)(softclip((PING_PONG ? 0.0f : in) + loopLpR - loopHpR) * 32767.0f);
        if (++dpos >= DELAY_MAX) dpos = 0;

        float oL = (dry + tapL) * vol, oR = (dry + tapR) * vol;
        // DC blocker on the outputs (the runaway feedback can drift)
        dcL += (oL - dcL) * 0.0005f;
        dcR += (oR - dcR) * 0.0005f;
        oL -= dcL; oR -= dcR;
        int16_t l = (int16_t)(softclip(oL) * 30000.0f);
        int16_t r = (int16_t)(softclip(oR) * 30000.0f);

        // 16-bit stereo: L in the low half, R in the high half of one
        // 32-bit I2S frame. The blocking per-sample write paces the loop
        // (see the Dexed firmware for why not the buffer API).
        int32_t frame = (uint16_t)l | ((int32_t)(uint16_t)r << 16);
        i2s.write(frame, true);
        usb_audio::push(l, r);
    }

    lfoView = lfoOut;
    echoTimeView = echoTime;
    gateView = gate || env > 0.02f;
}
