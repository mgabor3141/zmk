/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>

/*
 * Microphone mute latch. The keyboard owns this state: a press sends an
 * explicit MUTE or UNMUTE command (F23 / F24) and flips the latch, so the host
 * software stays stateless and a lost command is repaired by the next press.
 */
bool zmk_mic_mute_is_muted(void);

/* Sets the latch and raises zmk_mic_mute_state_changed when it actually changes. */
int zmk_mic_mute_set(bool muted);
