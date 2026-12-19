/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Scroll Lock that the keyboard owns.
 *
 * A press flips the latch and sends the Scroll Lock usage to the host; the lamp
 * follows the latch, never a host LED bit. Wayland compositors do not track
 * Scroll Lock as a lock modifier, so the keyboard is the only reliable state.
 */

#define DT_DRV_COMPAT zmk_behavior_scroll_lock

#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/keys.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/scroll_lock.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const bool locked = zmk_scroll_lock_is_locked();

    LOG_DBG("scroll lock: sending %s", locked ? "unlock" : "lock");

    /* A command, not a held key: press and release in one go. */
    raise_zmk_keycode_state_changed_from_encoded(SLCK, true, event.timestamp);
    raise_zmk_keycode_state_changed_from_encoded(SLCK, false, event.timestamp);

    zmk_scroll_lock_set(!locked);

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_scroll_lock_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_scroll_lock_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
