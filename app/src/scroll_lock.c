/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/scroll_lock.h>
#include <zmk/event_manager.h>
#include <zmk/events/scroll_lock_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static bool locked;

bool zmk_scroll_lock_is_locked(void) { return locked; }

int zmk_scroll_lock_set(bool locked_now) {
    if (locked_now == locked) {
        return 0;
    }
    locked = locked_now;
    LOG_DBG("scroll lock %s", locked ? "locked" : "unlocked");
    return raise_zmk_scroll_lock_state_changed((struct zmk_scroll_lock_state_changed){.locked = locked});
}
