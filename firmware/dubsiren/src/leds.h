#pragma once

#include <stdint.h>

namespace leds {

enum Slot : uint8_t {
    SLOT_PRESET = 0,
    SLOT_WOBBLE = 1,
    SLOT_ECHO   = 2,
};

void begin();
void set(Slot s, uint8_t r, uint8_t g, uint8_t b);
void flash(Slot s, uint8_t r, uint8_t g, uint8_t b, uint16_t ms);
void tick();

}  // namespace leds
