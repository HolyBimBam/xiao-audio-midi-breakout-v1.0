#include "leds.h"
#include "pins.h"

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>

namespace leds {

static Adafruit_NeoPixel strip(pins::NEOPIXEL_COUNT, pins::NEOPIXEL_DATA,
                               NEO_GRB + NEO_KHZ800);

struct Pixel {
    uint8_t r, g, b;
    uint32_t flash_until_ms;
    uint8_t base_r, base_g, base_b;
};

static Pixel state[pins::NEOPIXEL_COUNT];
static bool dirty = true;

void begin() {
    strip.begin();
    strip.setBrightness(40);  // keep current draw low; USB-only friendly
    strip.clear();
    strip.show();
    for (auto &p : state) p = {};
}

void set(Slot s, uint8_t r, uint8_t g, uint8_t b) {
    if ((int)s >= pins::NEOPIXEL_COUNT) return;
    state[s].base_r = r;
    state[s].base_g = g;
    state[s].base_b = b;
    if (state[s].flash_until_ms == 0) {
        state[s].r = r; state[s].g = g; state[s].b = b;
        dirty = true;
    }
}

void flash(Slot s, uint8_t r, uint8_t g, uint8_t b, uint16_t ms) {
    if ((int)s >= pins::NEOPIXEL_COUNT) return;
    state[s].r = r; state[s].g = g; state[s].b = b;
    state[s].flash_until_ms = millis() + ms;
    dirty = true;
}

void tick() {
    uint32_t now = millis();
    for (int i = 0; i < pins::NEOPIXEL_COUNT; ++i) {
        if (state[i].flash_until_ms && now >= state[i].flash_until_ms) {
            state[i].flash_until_ms = 0;
            state[i].r = state[i].base_r;
            state[i].g = state[i].base_g;
            state[i].b = state[i].base_b;
            dirty = true;
        }
    }
    if (!dirty) return;
    for (int i = 0; i < pins::NEOPIXEL_COUNT; ++i) {
        strip.setPixelColor(i, state[i].r, state[i].g, state[i].b);
    }
    strip.show();
    dirty = false;
}

}  // namespace leds
