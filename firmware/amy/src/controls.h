#pragma once

#include <stdint.h>

namespace controls {

void begin();

// Call frequently from loop(). Pots emit MIDI CC into AMY when they move
// past the deadband; buttons emit short events (next patch / panic).
void tick();

// Callbacks the main sketch supplies. The control layer doesn't know
// about AMY directly -- it just hands us 7-bit values and edge events.
using PotCallback   = void (*)(uint8_t index, uint8_t value7);
using ButtonCallback = void (*)(uint8_t index, bool pressed);

void on_pot(PotCallback cb);
void on_button(ButtonCallback cb);

}  // namespace controls
