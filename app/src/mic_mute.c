/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/mic_mute.h>
#include <zmk/event_manager.h>
#include <zmk/events/mic_mute_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static bool muted;

bool zmk_mic_mute_is_muted(void) { return muted; }

int zmk_mic_mute_set(bool muted_now) {
    if (muted_now == muted) {
        return 0;
    }
    muted = muted_now;
    LOG_DBG("mic %s", muted ? "muted" : "unmuted");
    return raise_zmk_mic_mute_state_changed((struct zmk_mic_mute_state_changed){.muted = muted});
}
