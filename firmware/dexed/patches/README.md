# Synth_Dexed patches for arduino-pico / RP2350

The vendored Synth_Dexed submodule (`firmware/dexed/lib/Synth_Dexed`)
needs two small adjustments before it will build cleanly on
arduino-pico + RP2350:

1. **`01-arduino-pico-compat.patch`** — adds `#include <Arduino.h>` to
   `src/compressor.h` and `src/dexed.cpp` (so `boolean` and `constrain`
   resolve), provides a `signed_saturate_rshift` implementation for
   non-Teensy non-`__circle__` builds, and exposes `Dexed::getSamples`
   publicly so it can be called from `main.cpp`.
2. **`Synth_Dexed_library.json`** — a PlatformIO library descriptor
   that drops `name.c` (Teensy USB MIDI name override) and
   `synth_dexed.cpp` (Teensy AudioStream wrapper) from the build.

## Applying

After a fresh `git submodule update --init --recursive`:

```bash
cd firmware/dexed/lib/Synth_Dexed
git apply ../../patches/01-arduino-pico-compat.patch
cp ../../patches/Synth_Dexed_library.json library.json
```

Verify the build with `pio run` from `firmware/dexed/`. RAM should sit
around 11%, flash around 9%.

## Why patches instead of a fork?

We could fork Synth_Dexed and pin the submodule to the fork, but the
patches are small and self-contained enough that this lighter approach
is fine. If upstream ever adds proper arduino-pico support, dropping
the patch is a one-line submodule bump.
