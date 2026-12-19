/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <zmk/event_manager.h>

struct zmk_scroll_lock_state_changed {
    bool locked;
};

ZMK_EVENT_DECLARE(zmk_scroll_lock_state_changed);
