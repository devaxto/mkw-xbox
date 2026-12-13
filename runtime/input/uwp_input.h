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

// Slots stay assigned until disconnected; generation advances when the primary controller changes.
uint32_t uwp_pad_update(uint32_t *primary_generation);
int uwp_pad_read(int player, UwpPadReading *out);
// A zero duration or two zero amplitudes cancels the pulse.
int uwp_pad_rumble(int player, uint16_t low, uint16_t high, uint32_t ms, int triggers);
// The UWP window may change focus on a different thread from the runtime's input poll.
void uwp_pad_set_active(int active);

#ifdef __cplusplus
}
#include <winrt/Windows.Gaming.Input.h>
UwpPadReading uwp_pad_decode(const winrt::Windows::Gaming::Input::GamepadReading &reading);
winrt::Windows::Gaming::Input::GamepadVibration uwp_pad_vibration(uint16_t low, uint16_t high, bool triggers);
#endif
