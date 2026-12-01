/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <zmk/event_manager.h>

struct zmk_mic_mute_state_changed {
    bool muted;
};

ZMK_EVENT_DECLARE(zmk_mic_mute_state_changed);
