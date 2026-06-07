// xiao-dexed-esp32s3 -- DX7 polyphony firmware for the Xiao ESP32-S3
// on the AMY breakout. Engine: Synth_Dexed (MSFA fork), same as the
// RP2350 build under firmware/dexed/.
//
// Architecture mirrors the RP2350 firmware:
//   - Core 0 (Arduino loop): USB MIDI, UART MIDI, pots, buttons, LEDs.
//   - Core 1 (FreeRTOS task): audio engine + I2S DMA writer.
//   - Inter-core comms via a FreeRTOS queue carrying packed uint32 cmds.
//
// On RP2350 we caps at 4 voices because arduino-pico's I2S library has
// a DMA-cycling quirk. ESP32-S3 has Espressif's mature I2S DMA driver
// (driver/i2s.h) and 8 MB PSRAM, so we should comfortably hit 8-12
// voices at 44.1 kHz. Sample rate bumped to 44100 here (RP2350 build
// runs at 32 kHz to relieve CPU).

#include <Arduino.h>
#include <driver/i2s.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <esp_wifi.h>
#include <esp_bt.h>
#include <dexed.h>

#include "pins.h"
#include "controls.h"
#include "leds.h"
#include "usb_midi.h"
#include "voices.h"

#define DBG(s) do { if (Serial) Serial.println(s); } while (0)

// ---------- audio config ----------
static constexpr uint32_t SAMPLE_RATE = DEXED_SAMPLE_RATE;
static constexpr uint16_t BLOCK_SIZE  = 64;        // Dexed's natural _N_
// DMA buffer sizing copied from esp32-microdexed: 8 * 512 frames =
// ~93 ms cushion at 44.1 kHz. Larger buffers tolerate the scheduling
// jitter from USB / NeoPixel / control polling on the other core.
static constexpr uint16_t I2S_DMA_BUFS    = 8;
static constexpr uint16_t I2S_DMA_BUFLEN  = 512;

// ---------- inter-core command queue ----------
// Same packing as the RP2350 firmware.
enum CmdType : uint8_t {
    CMD_MIDI           = 0,
    CMD_LOAD_PRESET    = 1,
    CMD_FILTER_CUTOFF  = 2,
};

static QueueHandle_t cmd_queue = nullptr;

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

static inline void post_cmd(uint32_t cmd) {
    if (cmd_queue) xQueueSend(cmd_queue, &cmd, 0);  // non-blocking
}

// ---------- preset state (core 0 view) ----------
static uint8_t preset_idx_core0 = 0;

// ---------- panel callbacks (run on core 0) ----------

static void on_pot(uint8_t index, uint8_t value7) {
    if (index >= 3) return;
    uint8_t v = 127 - value7;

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
        case 1: {  // pot 2 -- filter cutoff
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
    if (index == 0) {
        preset_idx_core0 = (preset_idx_core0 + 1) % DEXED_PRESET_COUNT;
        post_cmd(pack_preset(preset_idx_core0));
        leds::flash(leds::SLOT_PATCH, 60, 60, 255, 200);
    } else if (index == 1) {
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

// ---------- engine adapter (used from audio task / core 1) ----------
namespace engine {

// Measured ceiling on this build: 6 voices clean, 7+ starts to drop
// out under chord load (the OBXd filter is active and takes a chunk
// of the per-sample budget). Voice-stealing kicks in cleanly at this
// cap instead of allocating voices we can't render in time.
static constexpr uint8_t MAX_VOICES = 6;

// OBXd cutoff cap. At 44.1 kHz Nyquist is 22 kHz so the filter's 19 kHz
// top is safe, but we still leave a tiny margin against tanf() blow-up.
static constexpr float CUTOFF_MAX = 0.95f;
static float current_cutoff = CUTOFF_MAX;

static Dexed *dexed = nullptr;

void begin(uint32_t sample_rate) {
    dexed = new Dexed(MAX_VOICES, sample_rate);
    dexed->setMonoMode(false);
    dexed->setFilterCutoff(current_cutoff);
    dexed->setFilterResonance(0.0f);
    dexed->setGain(1.0f);
    dexed->activate();
}

void load_preset(uint8_t idx) {
    if (idx >= DEXED_PRESET_COUNT || !dexed) return;
    dexed->panic();
    dexed->loadVoiceParameters(const_cast<uint8_t*>(DEXED_PRESETS[idx]));
    dexed->doRefreshVoice();
}

void midi_in(uint8_t s, uint8_t d1, uint8_t d2) {
    if (!dexed) return;
    switch (s & 0xF0) {
        case 0x90: if (d2 == 0) dexed->keyup(d1); else dexed->keydown(d1, d2); break;
        case 0x80: dexed->keyup(d1); break;
        case 0xB0:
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

void set_filter_cutoff(uint8_t v7) {
    if (!dexed) return;
    current_cutoff = ((float)v7 / 127.0f) * CUTOFF_MAX;
    dexed->setFilterCutoff(current_cutoff);
}

// Render mono samples from the engine.
void render_mono(int16_t *mono, uint16_t frames) {
    if (!dexed) {
        for (uint16_t i = 0; i < frames; ++i) mono[i] = 0;
        return;
    }
    dexed->getSamples(mono, frames);
}

}  // namespace engine

// ---------- I2S (ESP-IDF driver) ----------

static void i2s_install_and_start() {
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate = SAMPLE_RATE;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count = I2S_DMA_BUFS;
    cfg.dma_buf_len = I2S_DMA_BUFLEN;     // samples per buffer
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = true;
    cfg.fixed_mclk = 0;

    ESP_ERROR_CHECK(i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL));

    i2s_pin_config_t pin_cfg = {};
    pin_cfg.mck_io_num   = I2S_PIN_NO_CHANGE;       // PCM5102A internal PLL
    pin_cfg.bck_io_num   = pins::I2S_BCK;
    pin_cfg.ws_io_num    = pins::I2S_LRCK;
    pin_cfg.data_out_num = pins::I2S_DIN;
    pin_cfg.data_in_num  = I2S_PIN_NO_CHANGE;
    ESP_ERROR_CHECK(i2s_set_pin(I2S_NUM_0, &pin_cfg));

    i2s_zero_dma_buffer(I2S_NUM_0);
}

// ---------- audio task (pinned to core 1) ----------

static void audio_task(void *param) {
    (void)param;

    // Engine + I2S init happen on this task so all engine state and
    // hardware access live on core 1.
    engine::begin(SAMPLE_RATE);
    engine::load_preset(0);
    i2s_install_and_start();

    int16_t mono[BLOCK_SIZE];
    int16_t stereo[BLOCK_SIZE * 2];

    while (true) {
        // Drain pending commands.
        uint32_t cmd;
        while (xQueueReceive(cmd_queue, &cmd, 0) == pdTRUE) {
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
                default: break;
            }
        }

        // Render block, duplicate mono -> stereo for the DAC.
        engine::render_mono(mono, BLOCK_SIZE);
        for (uint16_t i = 0; i < BLOCK_SIZE; ++i) {
            stereo[2 * i + 0] = mono[i];
            stereo[2 * i + 1] = mono[i];
        }

        // Blocking write -- the I2S DMA paces us perfectly.
        size_t written = 0;
        i2s_write(I2S_NUM_0, stereo, sizeof(stereo), &written, portMAX_DELAY);
    }
}

// ---------- setup / loop (core 0) ----------

void setup() {
    Serial.begin(115200);
    DBG("[core0] serial up");

    // Free CPU cycles for audio by shutting down Wi-Fi and BT
    // controllers. arduino-esp32 boots them by default even if we
    // never call WiFi.begin(). Errors are non-fatal -- they just mean
    // the subsystem wasn't initialised in the first place.
    esp_wifi_stop();
    esp_wifi_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
    DBG("[core0] wifi/bt down");

    usb_midi::begin("xiao-dexed-esp32s3");
    usb_midi::on_midi(on_usb_midi);
    DBG("[core0] usb midi up");

    leds::begin();
    leds::set(leds::SLOT_STATUS, 255, 60,  0);
    leds::set(leds::SLOT_PATCH,  0,   255, 0);
    leds::set(leds::SLOT_MIDI,   0,   60,  255);
    leds::tick();
    DBG("[core0] leds up");

    controls::begin();
    controls::on_pot(on_pot);
    controls::on_button(on_button);
    DBG("[core0] controls up");

    // Hardware MIDI on UART1.
    Serial1.begin(31250, SERIAL_8N1, pins::MIDI_RX, pins::MIDI_TX);
    DBG("[core0] uart midi up");

    // Inter-core queue + audio task pinned to core 1. The task runs at
    // the highest priority so it never gets preempted by housekeeping.
    cmd_queue = xQueueCreate(64, sizeof(uint32_t));
    xTaskCreatePinnedToCore(audio_task, "audio", 16384, NULL,
                            configMAX_PRIORITIES - 1, NULL, 1);
    DBG("[core0] audio task spawned on core 1");
}

void loop() {
    usb_midi::poll();
    usb_midi::tick();

    // UART MIDI: drain 3-byte messages into the FIFO.
    while (Serial1.available() >= 3) {
        uint8_t s = Serial1.read();
        if ((s & 0x80) == 0) continue;
        uint8_t d1 = Serial1.read();
        uint8_t d2 = Serial1.read();
        post_cmd(pack_midi(s, d1, d2));
    }

    controls::tick();
    leds::tick();

    delay(1);  // cooperatively yield -- FreeRTOS scheduler likes this
}
