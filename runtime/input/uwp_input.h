// Windows.Gaming.Input controller snapshots for the SDL-free UWP runtime.
#pragma once

#include <stdint.h>
#include "input_map.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t down[PAD_COUNT];
    int16_t lx, ly, rx, ry;  // Positive Y is up.
} UwpPadReading;

// All calls are serialized by the runtime's input lock. Slots stay assigned
// until disconnected; generation advances when the primary controller changes.
uint32_t uwp_pad_update(uint32_t *primary_generation);
int uwp_pad_read(int player, UwpPadReading *out);

#ifdef __cplusplus
}
#include <winrt/Windows.Gaming.Input.h>
UwpPadReading uwp_pad_decode(const winrt::Windows::Gaming::Input::GamepadReading &reading);
#endif
