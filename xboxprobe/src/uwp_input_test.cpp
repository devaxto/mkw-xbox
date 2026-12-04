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
    std::puts("UWP input: button positions, trigger thresholds, signed axes, and empty reads passed");
    return 0;
}
