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
using winrt::Windows::Gaming::Input::GamepadVibration;

namespace {
struct Apartment {
    HRESULT result = RoInitialize(RO_INIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(result)) RoUninitialize(); }
};

bool has_apartment() {
    thread_local Apartment apartment;
    return SUCCEEDED(apartment.result) || apartment.result == RPC_E_CHANGED_MODE;
}

// Window focus and vibration timers can change the same slot as the input poll.
SRWLOCK slots_lock = SRWLOCK_INIT;
struct SlotLock {
    SlotLock() { AcquireSRWLockExclusive(&slots_lock); }
    ~SlotLock() { ReleaseSRWLockExclusive(&slots_lock); }
};

struct Slot {
    Gamepad pad{nullptr};
    PTP_TIMER vibration_timer = nullptr;  // Created lazily, one per slot.
    ULONGLONG vibration_deadline = 0;
    ULONGLONG timer_deadline = 0;
    GamepadVibration applied{};

    ~Slot() {
        if (!vibration_timer) return;
        {
            SlotLock lock;
            vibration_deadline = 0;
            SetThreadpoolTimer(vibration_timer, nullptr, 0, 0);
        }
        WaitForThreadpoolTimerCallbacks(vibration_timer, TRUE);
        CloseThreadpoolTimer(vibration_timer);
    }
};
std::array<Slot, INPUT_MAX_PLAYERS> slots{};
uint32_t primary_generation;
ULONGLONG rescan_at;
bool input_active = true;

bool apply_vibration(Slot &slot, GamepadVibration const &value) {
    auto const &old = slot.applied;
    if (old.LeftMotor == value.LeftMotor && old.RightMotor == value.RightMotor
        && old.LeftTrigger == value.LeftTrigger && old.RightTrigger == value.RightTrigger) return true;
    try {
        slot.pad.Vibration(value);
        slot.applied = value;
        return true;
    } catch (winrt::hresult_error const &) {
        return false;
    }
}

void arm_vibration_timer(Slot &slot, ULONGLONG now) {
    uint64_t ticks = 0ull - (slot.vibration_deadline - now) * 10000ull;
    FILETIME due{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    SetThreadpoolTimer(slot.vibration_timer, &due, 0, 0);
    slot.timer_deadline = slot.vibration_deadline;
}

bool stop_vibration(Slot &slot) {
    if (slot.timer_deadline) SetThreadpoolTimer(slot.vibration_timer, nullptr, 0, 0);
    slot.vibration_deadline = 0;
    slot.timer_deadline = 0;
    return apply_vibration(slot, {});
}

void detach(Slot &slot) {
    if (!slot.pad) return;
    (void)stop_vibration(slot);
    slot.pad = nullptr;
    slot.applied = {};
}

void CALLBACK expire_vibration(PTP_CALLBACK_INSTANCE, void *context, PTP_TIMER) {
    if (!has_apartment()) return;
    SlotLock lock;
    auto &slot = *static_cast<Slot *>(context);
    if (!slot.vibration_deadline) return;
    ULONGLONG now = GetTickCount64();
    // A replacement may have extended the pulse since this callback was queued.
    if (now < slot.vibration_deadline) arm_vibration_timer(slot, now);
    else (void)stop_vibration(slot);
}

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
    SlotLock lock;
    ULONGLONG now = GetTickCount64();
    if (input_active && now >= rescan_at && has_apartment()) {
        auto primary = slots[0].pad;
        try {
            auto connected = Gamepad::Gamepads();
            for (auto &slot : slots) {
                uint32_t index;
                if (slot.pad && !connected.IndexOf(slot.pad, index)) detach(slot);
            }
            for (auto const &pad : connected) {
                auto assigned = std::find_if(slots.begin(), slots.end(), [&](Slot const &slot) { return slot.pad == pad; });
                if (assigned != slots.end()) continue;
                auto free_slot = std::find_if(slots.begin(), slots.end(), [](Slot const &slot) { return !slot.pad; });
                if (free_slot == slots.end()) break;
                free_slot->pad = pad;
            }
        } catch (winrt::hresult_error const &) {
            for (auto &slot : slots) detach(slot);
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
    if (player < 0 || player >= INPUT_MAX_PLAYERS) return 0;
    SlotLock lock;
    auto &slot = slots[player];
    if (!slot.pad) return 0;
    if (!input_active) return 1;   // Neutral sample with the same player assignment.
    if (!has_apartment()) return 0;
    try {
        *out = uwp_pad_decode(slot.pad.GetCurrentReading());
        return 1;
    } catch (winrt::hresult_error const &) {
        detach(slot);
        if (player == 0) ++primary_generation;
        rescan_at = 0;
        return 0;
    }
}

GamepadVibration uwp_pad_vibration(uint16_t low, uint16_t high, bool triggers) {
    GamepadVibration value{};
    value.LeftMotor = low / 65535.0;
    value.RightMotor = high / 65535.0;
    if (triggers) value.LeftTrigger = value.RightTrigger = value.RightMotor;
    return value;
}

int uwp_pad_rumble(int player, uint16_t low, uint16_t high, uint32_t ms, int triggers) {
    if (player < 0 || player >= INPUT_MAX_PLAYERS) return 0;
    SlotLock lock;
    auto &slot = slots[player];
    if (!input_active || !slot.pad || !has_apartment()) return 0;
    if (!ms || (!low && !high)) return stop_vibration(slot);
    if (!slot.vibration_timer) slot.vibration_timer = CreateThreadpoolTimer(expire_vibration, &slot, nullptr);
    if (!slot.vibration_timer || !apply_vibration(slot, uwp_pad_vibration(low, high, triggers != 0))) return 0;
    ULONGLONG now = GetTickCount64();
    slot.vibration_deadline = now + ms;
    // Keep an earlier wakeup when a stream of commands extends the pulse.
    if (!slot.timer_deadline || slot.vibration_deadline < slot.timer_deadline) arm_vibration_timer(slot, now);
    return 1;
}

void uwp_pad_set_active(int active) {
    SlotLock lock;
    bool const enabled = active != 0;
    if (enabled == input_active) return;
    input_active = enabled;
    rescan_at = 0;
    if (!enabled && has_apartment()) {
        for (auto &slot : slots)
            if (slot.pad) (void)stop_vibration(slot);
    }
}
