// DualSense haptics from the game's HD rumble on the PS5 (ps5_haptics.c; MKW_PS5_HAPTICS).
#pragma once

// 1 while the haptic path plays player 1's rumble; starts it on the first call unless MKW_PS5_HAPTICS=0.
// 0: switched off, or it failed and the two-motor rumble (input_rumble) goes on as before.
int ps5_haptics_active(void);
// One side's HD rumble value (side 0 left, 1 right), amplitudes already scaled by the player's rumble settings.
void ps5_haptics_set(int side, float amp_low, float freq_low, float amp_high, float freq_high);
