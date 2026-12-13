// Feed synthetic GamepadReading snapshots through the UWP controller adapter.
#include <cstdio>
#include <limits>

#include "../../runtime/input/input.h"
#include "../../runtime/input/uwp_input.h"

using winrt::Windows::Gaming::Input::GamepadButtons;
using winrt::Windows::Gaming::Input::GamepadReading;

int main() {
    GamepadReading raw{};
    raw.Buttons = GamepadButtons::A | GamepadButtons::Y | GamepadButtons::View | GamepadButtons::DPadUp;
    raw.LeftTrigger = 0.5;
    raw.RightTrigger = 0.75;
    raw.LeftThumbstickX = -1.0;
    raw.LeftThumbstickY = 1.0;
    raw.RightThumbstickX = 0.5;
    raw.RightThumbstickY = std::numeric_limits<double>::quiet_NaN();

    UwpPadReading mapped = uwp_pad_decode(raw);
    if (!mapped.down[PAD_SOUTH] || !mapped.down[PAD_NORTH] || !mapped.down[PAD_BACK]
        || !mapped.down[PAD_DPAD_UP] || !mapped.down[PAD_ZR] || mapped.down[PAD_ZL]
        || mapped.down[PAD_EAST] || mapped.lx != -32767 || mapped.ly != 32767
        || mapped.rx != 16384 || mapped.ry != 0) return 1;

    uint32_t generation = 0;
    uint32_t mask = uwp_pad_update(&generation);
    if (mask >> INPUT_MAX_PLAYERS) return 1;
    if (uwp_pad_read(-1, &mapped) || mapped.lx || mapped.down[PAD_SOUTH]) return 1;
    if (uwp_pad_read(INPUT_MAX_PLAYERS, &mapped)) return 1;
    auto vibration = uwp_pad_vibration(65535, 32768, false);
    if (vibration.LeftMotor != 1.0 || vibration.RightMotor != 32768.0 / 65535.0
        || vibration.LeftTrigger || vibration.RightTrigger) return 1;
    vibration = uwp_pad_vibration(0, 65535, true);
    if (vibration.LeftMotor || vibration.RightMotor != 1.0
        || vibration.LeftTrigger != 1.0 || vibration.RightTrigger != 1.0) return 1;
    if (uwp_pad_rumble(-1, 65535, 0, 20, 0) || uwp_pad_rumble(INPUT_MAX_PLAYERS, 65535, 0, 20, 0)) return 1;
    uwp_pad_set_active(0);
    uint32_t inactive_generation = 0;
    if (uwp_pad_update(&inactive_generation) != mask || inactive_generation != generation) return 1;
    for (int player = 0; player < INPUT_MAX_PLAYERS; ++player) {
        bool connected = (mask & (1u << player)) != 0;
        if ((uwp_pad_read(player, &mapped) != 0) != connected || mapped.lx || mapped.ly || mapped.rx || mapped.ry
            || uwp_pad_rumble(player, 65535, 65535, 20, 1)) return 1;
        for (auto down : mapped.down) if (down) return 1;
    }
    uwp_pad_set_active(1);
    std::puts("UWP input: button positions, triggers, axes, vibration, and inactive input passed");
    return 0;
}
