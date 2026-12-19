/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/kernel.h>
#include <zmk/event_manager.h>

/*
 * Layer state as received from the split central. Raised on a peripheral when
 * the central tells it which layers are active, so features that depend on
 * layer state (the RGB layer hints) can work off-center.
 */
struct zmk_split_layer_state_changed {
    uint32_t layer_state;
    bool hints_gate;
    bool mic_muted;
    bool scroll_locked;
};

ZMK_EVENT_DECLARE(zmk_split_layer_state_changed);
