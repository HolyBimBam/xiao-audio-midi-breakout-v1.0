// xiao-dexed-esp32s3-idf -- pure ESP-IDF DX7 firmware on Xiao ESP32-S3.
//
// Pass 3: audio + USB MIDI + pots + buttons + NeoPixels. All wired up.
//
// Tasks:
//   - audio_task   (core 1, max priority): engine + I2S writer
//   - usb_midi     (core 0)              : drains TinyUSB MIDI FIFO
//   - controls     (core 0)              : polls 3 pots + 2 buttons,
//                                          updates NeoPixels in place
//   - tinyusb_task (managed by esp_tinyusb)
//
// Inter-task comms: one FreeRTOS QueueHandle_t carrying packed uint32
// commands. Audio task drains it once per render block.

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <driver/i2s.h>
#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_log.h>
#include <esp_attr.h>
#include <esp_timer.h>
#include <led_strip.h>
#include <tinyusb.h>
#include <class/midi/midi_device.h>

#include <dexed.h>

#include "pins.h"
#include "voices.h"

static const char *TAG = "dexed-idf";

static constexpr uint32_t SAMPLE_RATE   = DEXED_SAMPLE_RATE;
static constexpr uint16_t BLOCK_SIZE    = 64;
static constexpr uint16_t I2S_DMA_BUFS  = 8;
static constexpr uint16_t I2S_DMA_LEN   = 512;
// Measured ceiling on Xiao ESP32-S3 + Synth_Dexed at 44.1 kHz with the
// OBXd filter active: 6 voices. Setting MAX_VOICES higher just
// allocates voices the LX7 FPU can't render before the next block --
// new notes get stolen-and-silent instead of stealing-and-singing.
// The realistic next polyphony step would be either:
//   - IRAM_ATTR + internal-SRAM LUT placement on Synth_Dexed (1-2 more)
//   - A fixed-point FM engine like picoX7's (avoids the FPU bottleneck)
//   - A faster MCU (Teensy 4.1 = 12-16 voices on the same engine)
static constexpr uint8_t  MAX_VOICES    = 6;

static Dexed *dexed = nullptr;

// ---------- inter-task command queue ----------
enum CmdType : uint8_t {
    CMD_MIDI          = 0,
    CMD_LOAD_PRESET   = 1,
    CMD_FILTER_CUTOFF = 2,  // pot 2 value (0..127)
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

static inline void post_cmd(uint32_t c) {
    if (cmd_queue) xQueueSend(cmd_queue, &c, 0);
}

// ---------- USB descriptor ----------
#define EPNUM_MIDI_OUT  0x01
#define EPNUM_MIDI_IN   0x81

static const tusb_desc_device_t desc_device = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A,
    .idProduct          = 0x4020,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

static uint8_t const desc_configuration[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0,
                          TUD_CONFIG_DESC_LEN + TUD_MIDI_DESC_LEN,
                          0, 100),
    TUD_MIDI_DESCRIPTOR(0, 0, EPNUM_MIDI_OUT, EPNUM_MIDI_IN, 64),
};

static const char *string_desc_arr[] = {
    (const char[]){0x09, 0x04},
    "PinkCloud Engineering",
    "xiao-dexed-esp32s3-idf",
    "0001",
    "xiao-dexed-esp32s3-idf MIDI",
};

// ---------- engine API (called from audio task) ----------
namespace engine {

static float current_cutoff = 0.95f;

static void load_preset(uint8_t idx) {
    if (idx >= DEXED_PRESET_COUNT || !dexed) return;
    dexed->panic();
    dexed->loadVoiceParameters(const_cast<uint8_t*>(DEXED_PRESETS[idx]));
    dexed->doRefreshVoice();
}

static void midi_in(uint8_t s, uint8_t d1, uint8_t d2) {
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

static void set_filter_cutoff(uint8_t v7) {
    if (!dexed) return;
    // 0..127 -> 0..0.95 (capped below tanf-blow-up territory).
    current_cutoff = ((float)v7 / 127.0f) * 0.95f;
    dexed->setFilterCutoff(current_cutoff);
}

}  // namespace engine

// ---------- I2S ----------
static void i2s_install_and_start() {
    i2s_config_t cfg = {};
    cfg.mode                 = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate          = SAMPLE_RATE;
    cfg.bits_per_sample      = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format       = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags     = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count        = I2S_DMA_BUFS;
    cfg.dma_buf_len          = I2S_DMA_LEN;
    cfg.use_apll             = false;
    cfg.tx_desc_auto_clear   = true;
    cfg.fixed_mclk           = 0;
    ESP_ERROR_CHECK(i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL));

    i2s_pin_config_t pin_cfg = {};
    pin_cfg.mck_io_num   = I2S_PIN_NO_CHANGE;
    pin_cfg.bck_io_num   = pins::I2S_BCK;
    pin_cfg.ws_io_num    = pins::I2S_LRCK;
    pin_cfg.data_out_num = pins::I2S_DIN;
    pin_cfg.data_in_num  = I2S_PIN_NO_CHANGE;
    ESP_ERROR_CHECK(i2s_set_pin(I2S_NUM_0, &pin_cfg));
    i2s_zero_dma_buffer(I2S_NUM_0);
}

// ---------- audio task (core 1) ----------
static void audio_task(void *arg) {
    ESP_LOGI(TAG, "[audio] init engine on core %d", xPortGetCoreID());
    dexed = new Dexed(MAX_VOICES, SAMPLE_RATE);
    dexed->setMonoMode(false);
    dexed->setFilterCutoff(engine::current_cutoff);
    dexed->setFilterResonance(0.0f);
    dexed->setGain(1.0f);
    dexed->activate();
    engine::load_preset(0);

    i2s_install_and_start();
    ESP_LOGI(TAG, "[audio] i2s up at %u Hz", (unsigned)SAMPLE_RATE);

    int16_t mono[BLOCK_SIZE];
    int16_t stereo[BLOCK_SIZE * 2];

    while (true) {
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
            }
        }

        dexed->getSamples(mono, BLOCK_SIZE);
        for (uint16_t i = 0; i < BLOCK_SIZE; ++i) {
            stereo[2 * i + 0] = mono[i];
            stereo[2 * i + 1] = mono[i];
        }
        size_t written = 0;
        i2s_write(I2S_NUM_0, stereo, sizeof(stereo), &written, portMAX_DELAY);
    }
}

// ---------- USB MIDI task (core 0) ----------
static void usb_midi_task(void *arg) {
    ESP_LOGI(TAG, "[usb-midi] running on core %d", xPortGetCoreID());
    uint8_t packet[4];
    while (true) {
        while (tud_midi_n_packet_read(0, packet)) {
            uint8_t cin = packet[0] & 0x0F;
            uint8_t s = packet[1], d1 = packet[2], d2 = packet[3];
            uint8_t len;
            switch (cin) {
                case 0x8: case 0x9: case 0xA: case 0xB: case 0xE: len = 3; break;
                case 0xC: case 0xD: len = 2; break;
                case 0xF: len = 1; break;
                default: len = 0; break;
            }
            if (len > 0) post_cmd(pack_midi(s, d1, d2));
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// ---------- controls + NeoPixels (core 0) ----------
// Owns the ADC unit for pots, the GPIO for buttons, and the led_strip.

static adc_oneshot_unit_handle_t adc1 = nullptr;
static led_strip_handle_t led_strip = nullptr;

// Map our pot pin GPIOs to ADC1 channels.
//   GPIO1 -> ADC1_CH0
//   GPIO2 -> ADC1_CH1
//   GPIO3 -> ADC1_CH2
static constexpr adc_channel_t POT_CHANNELS[3] = {
    ADC_CHANNEL_0,
    ADC_CHANNEL_1,
    ADC_CHANNEL_2,
};

static uint8_t preset_idx = 0;

static void controls_init() {
    // ADC1 oneshot for pots.
    adc_oneshot_unit_init_cfg_t unit_cfg = {};
    unit_cfg.unit_id = ADC_UNIT_1;
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_cfg, &adc1));
    adc_oneshot_chan_cfg_t ch_cfg = {};
    ch_cfg.atten    = ADC_ATTEN_DB_12;
    ch_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    for (int i = 0; i < 3; ++i) {
        ESP_ERROR_CHECK(adc_oneshot_config_channel(adc1, POT_CHANNELS[i], &ch_cfg));
    }

    // Buttons. pin 2 -> GND bodge on each switch -> press = LOW.
    gpio_config_t btn_cfg = {};
    btn_cfg.pin_bit_mask = (1ULL << pins::SW1) | (1ULL << pins::SW2);
    btn_cfg.mode         = GPIO_MODE_INPUT;
    btn_cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    btn_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    btn_cfg.intr_type    = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));

    // NeoPixel chain on D5 / GPIO6 via RMT.
    led_strip_config_t strip_cfg = {};
    strip_cfg.strip_gpio_num   = pins::NEOPIXEL_DATA;
    strip_cfg.max_leds         = pins::NEOPIXEL_COUNT;
    strip_cfg.led_pixel_format = LED_PIXEL_FORMAT_GRB;
    strip_cfg.led_model        = LED_MODEL_WS2812;
    strip_cfg.flags.invert_out = false;
    led_strip_rmt_config_t rmt_cfg = {};
    rmt_cfg.clk_src        = RMT_CLK_SRC_DEFAULT;
    rmt_cfg.resolution_hz  = 10 * 1000 * 1000;
    rmt_cfg.flags.with_dma = false;
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &led_strip));
    led_strip_clear(led_strip);

    // Boot signature: amber / green / blue.
    led_strip_set_pixel(led_strip, 0, 255,  60,   0);
    led_strip_set_pixel(led_strip, 1,   0, 255,   0);
    led_strip_set_pixel(led_strip, 2,   0,  60, 255);
    led_strip_refresh(led_strip);
}

static void controls_task(void *arg) {
    ESP_LOGI(TAG, "[controls] running on core %d", xPortGetCoreID());
    controls_init();

    // Per-pot smoothing state.
    struct PotState {
        uint16_t ema;
        uint8_t  last7;
        bool     seeded;
    };
    PotState pots[3] = {};
    for (auto &p : pots) p.last7 = 0xFF;

    // Per-button debounce state.
    struct BtnState {
        bool last_stable;
        bool last_raw;
        uint32_t last_edge_ms;
    };
    BtnState btns[2] = {};
    const int btn_pins[2] = {pins::SW1, pins::SW2};

    auto led_set = [](uint8_t slot, uint8_t r, uint8_t g, uint8_t b) {
        if (!led_strip) return;
        led_strip_set_pixel(led_strip, slot, r, g, b);
        led_strip_refresh(led_strip);
    };

    while (true) {
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

        // --- pots ---
        for (int i = 0; i < 3; ++i) {
            int raw = 0;
            adc_oneshot_read(adc1, POT_CHANNELS[i], &raw);  // 0..4095 (12-bit)
            if (!pots[i].seeded) {
                pots[i].ema = raw;
                pots[i].seeded = true;
            } else {
                pots[i].ema = pots[i].ema +
                              ((int32_t)raw - (int32_t)pots[i].ema) / 4;
            }
            uint8_t v7 = pots[i].ema >> 5;          // 12-bit -> 7-bit
            uint8_t diff = (v7 > pots[i].last7) ? (v7 - pots[i].last7)
                                                : (pots[i].last7 - v7);
            if (diff > 1) {
                pots[i].last7 = v7;
                // Pots wired so CW = lower raw -> invert.
                uint8_t v = 127 - v7;
                switch (i) {
                    case 0: {  // preset scroll
                        uint8_t idx = ((uint16_t)v * DEXED_PRESET_COUNT) / 128;
                        if (idx >= DEXED_PRESET_COUNT) idx = DEXED_PRESET_COUNT - 1;
                        if (idx != preset_idx) {
                            preset_idx = idx;
                            post_cmd(pack_preset(idx));
                            ESP_LOGI(TAG, "[preset] %u %s",
                                     idx, DEXED_PRESET_NAMES[idx]);
                        }
                        uint8_t hue = (idx * 53) & 0xFF;
                        led_set(0, hue, 255 - hue, 80);
                        break;
                    }
                    case 1: {  // filter cutoff
                        post_cmd(pack_cutoff(v));
                        led_set(1, 80, 255 - v * 2, v * 2);
                        break;
                    }
                    case 2: {  // volume (CC 7)
                        post_cmd(pack_midi(0xB0, 7, v));
                        led_set(2, v * 2, 80, 200);
                        break;
                    }
                }
            }
        }

        // --- buttons ---
        for (int i = 0; i < 2; ++i) {
            bool raw = gpio_get_level((gpio_num_t)btn_pins[i]) == 0;
            if (raw != btns[i].last_raw) {
                btns[i].last_raw = raw;
                btns[i].last_edge_ms = now_ms;
            }
            if (raw != btns[i].last_stable &&
                (now_ms - btns[i].last_edge_ms) >= 5) {
                btns[i].last_stable = raw;
                if (raw) {
                    // Press edge: SW1 = next preset, SW2 = prev.
                    if (i == 0) preset_idx = (preset_idx + 1) % DEXED_PRESET_COUNT;
                    else        preset_idx = (preset_idx == 0)
                                              ? (DEXED_PRESET_COUNT - 1)
                                              : (preset_idx - 1);
                    post_cmd(pack_preset(preset_idx));
                    ESP_LOGI(TAG, "[sw%d] preset %u %s", i + 1,
                             preset_idx, DEXED_PRESET_NAMES[preset_idx]);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

// ---------- app_main ----------
extern "C" void app_main(void) {
    ESP_LOGI(TAG, "boot -- xiao-dexed-esp32s3-idf");

    cmd_queue = xQueueCreate(64, sizeof(uint32_t));

    tinyusb_config_t tusb_cfg = {};
    tusb_cfg.device_descriptor        = &desc_device;
    tusb_cfg.string_descriptor        = string_desc_arr;
    tusb_cfg.string_descriptor_count  = sizeof(string_desc_arr) /
                                        sizeof(string_desc_arr[0]);
    tusb_cfg.external_phy             = false;
    tusb_cfg.configuration_descriptor = desc_configuration;
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    ESP_LOGI(TAG, "tinyusb installed");

    xTaskCreatePinnedToCore(usb_midi_task, "usb_midi", 4096, NULL, 5, NULL, 0);
    xTaskCreatePinnedToCore(controls_task, "controls", 4096, NULL, 4, NULL, 0);
    xTaskCreatePinnedToCore(audio_task,    "audio",   16384, NULL,
                            configMAX_PRIORITIES - 1, NULL, 1);
}
