// Adapter from WinRT gamepads to the runtime's platform-neutral pad positions.
#include <windows.h>
#include <roapi.h>
#include <winrt/Windows.Foundation.Collections.h>

#include "uwp_input.h"
#include "input.h"

#include <algorithm>
#include <array>
#include <cmath>

using winrt::Windows::Gaming::Input::Gamepad;
using winrt::Windows::Gaming::Input::GamepadButtons;
using winrt::Windows::Gaming::Input::GamepadReading;

namespace {
struct Apartment {
    HRESULT result = RoInitialize(RO_INIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(result)) RoUninitialize(); }
};

bool has_apartment() {
    thread_local Apartment apartment;
    return SUCCEEDED(apartment.result) || apartment.result == RPC_E_CHANGED_MODE;
}

struct Slot { Gamepad pad{nullptr}; };
std::array<Slot, INPUT_MAX_PLAYERS> slots{};
uint32_t primary_generation;
ULONGLONG rescan_at;

int16_t axis(double value) {
    return std::isfinite(value) ? static_cast<int16_t>(std::lround(std::clamp(value, -1.0, 1.0) * 32767)) : 0;
}
}

UwpPadReading uwp_pad_decode(const GamepadReading &reading) {
    static constexpr GamepadButtons positions[] = {
        GamepadButtons::A, GamepadButtons::B, GamepadButtons::X, GamepadButtons::Y,
        GamepadButtons::LeftThumbstick, GamepadButtons::RightThumbstick,
        GamepadButtons::LeftShoulder, GamepadButtons::RightShoulder, GamepadButtons::Menu, GamepadButtons::View,
        GamepadButtons::DPadLeft, GamepadButtons::DPadUp, GamepadButtons::DPadRight, GamepadButtons::DPadDown
    };
    static_assert(ARRAYSIZE(positions) == PAD_ZL - PAD_SOUTH);
    UwpPadReading out{};
    for (unsigned index = 0; index < ARRAYSIZE(positions); ++index)
        out.down[PAD_SOUTH + index] = (reading.Buttons & positions[index]) != GamepadButtons::None;
    out.down[PAD_ZL] = reading.LeftTrigger > 0.5;
    out.down[PAD_ZR] = reading.RightTrigger > 0.5;
    out.lx = axis(reading.LeftThumbstickX);
    out.ly = axis(reading.LeftThumbstickY);
    out.rx = axis(reading.RightThumbstickX);
    out.ry = axis(reading.RightThumbstickY);
    return out;
}

uint32_t uwp_pad_update(uint32_t *generation) {
    ULONGLONG now = GetTickCount64();
    if (now >= rescan_at && has_apartment()) {
        auto primary = slots[0].pad;
        try {
            auto connected = Gamepad::Gamepads();
            for (auto &slot : slots) {
                uint32_t index;
                if (slot.pad && !connected.IndexOf(slot.pad, index)) slot.pad = nullptr;
            }
            for (auto const &pad : connected) {
                auto assigned = std::find_if(slots.begin(), slots.end(), [&](Slot const &slot) { return slot.pad == pad; });
                if (assigned != slots.end()) continue;
                auto free_slot = std::find_if(slots.begin(), slots.end(), [](Slot const &slot) { return !slot.pad; });
                if (free_slot == slots.end()) break;
                free_slot->pad = pad;
            }
        } catch (winrt::hresult_error const &) {
            slots.fill(Slot{});
        }
        if (primary != slots[0].pad) ++primary_generation;
        rescan_at = now + 250;
    }
    *generation = primary_generation;
    uint32_t connected = 0;
    for (unsigned index = 0; index < slots.size(); ++index)
        if (slots[index].pad) connected |= 1u << index;
    return connected;
}

int uwp_pad_read(int player, UwpPadReading *out) {
    *out = {};
    if (player < 0 || player >= INPUT_MAX_PLAYERS || !slots[player].pad || !has_apartment()) return 0;
    try {
        *out = uwp_pad_decode(slots[player].pad.GetCurrentReading());
        return 1;
    } catch (winrt::hresult_error const &) {
        slots[player].pad = nullptr;
        if (player == 0) ++primary_generation;
        rescan_at = 0;
        return 0;
    }
}
