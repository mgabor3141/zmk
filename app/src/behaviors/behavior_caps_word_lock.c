/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Caps Word key with a latch on double tap.
 *
 *  - double tap: turn Caps Word off and latch a real Caps Lock on the host
 *  - tap while Caps Lock is latched: release it, start no Caps Word
 *  - otherwise: the plain Caps Word toggle
 *
 * The host's Caps Lock LED is the memory. That is what makes "until tapped
 * again" work without the keyboard keeping state of its own.
 */

#define DT_DRV_COMPAT zmk_behavior_caps_word_lock

#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/keys.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid_indicators.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define CAPS_WORD_LOCK_DOUBLE_TAP_MS 300

/* The Caps Word behaviour this key wraps. */
#if !DT_NODE_HAS_STATUS(DT_NODELABEL(caps_word_custom), okay)
#error "caps_word_lock needs a caps_word_custom node to wrap"
#endif

/* HID indicator bit for Caps Lock, as the HID LED report orders them. */
#define ZMK_LED_CAPSLOCK_BIT BIT(1)

static const struct zmk_behavior_binding caps_word_binding = {
    .behavior_dev = DEVICE_DT_NAME(DT_NODELABEL(caps_word_custom)),
    .param1 = 0,
    .param2 = 0,
};

static int64_t last_press;

static bool caps_lock_latched(void) {
    return (zmk_hid_indicators_get_current_profile() & ZMK_LED_CAPSLOCK_BIT) != 0;
}

static void toggle_caps_lock(int64_t timestamp) {
    /* A tap, not a hold: press and release in one go. */
    raise_zmk_keycode_state_changed_from_encoded(CAPSLOCK, true, timestamp);
    raise_zmk_keycode_state_changed_from_encoded(CAPSLOCK, false, timestamp);
}

static void tap_caps_word(struct zmk_behavior_binding_event event) {
    zmk_behavior_invoke_binding((struct zmk_behavior_binding *)&caps_word_binding, event, true);
}

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const bool latched = caps_lock_latched();
    const bool double_tap =
        last_press != 0 && event.timestamp - last_press <= CAPS_WORD_LOCK_DOUBLE_TAP_MS;

    if (latched) {
        /* Release the latch; a Caps Word is not started by this press. */
        LOG_DBG("caps lock released");
        toggle_caps_lock(event.timestamp);
        last_press = 0;
        return ZMK_BEHAVIOR_OPAQUE;
    }

    if (double_tap) {
        /* Replace Caps Word with a real Caps Lock. */
        LOG_DBG("caps word latched to caps lock");
        tap_caps_word(event); /* toggles Caps Word off */
        toggle_caps_lock(event.timestamp);
        last_press = 0;
        return ZMK_BEHAVIOR_OPAQUE;
    }

    last_press = event.timestamp;
    tap_caps_word(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_caps_word_lock_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_caps_word_lock_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
