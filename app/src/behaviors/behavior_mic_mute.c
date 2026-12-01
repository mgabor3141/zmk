/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Microphone mute that the keyboard owns.
 *
 * A press sends an explicit command instead of a toggle: MUTE (F23) when the
 * latch says unmuted, UNMUTE (F24) when it says muted, then the latch flips.
 * With a toggle, a lost key would corrupt the state for good; with two explicit
 * commands the two sides converge again on the next press.
 */

#define DT_DRV_COMPAT zmk_behavior_mic_mute

#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/keys.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/mic_mute.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Private keycodes the host software listens for. */
#define MIC_MUTE_KEY F23
#define MIC_UNMUTE_KEY F24

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const bool muted = zmk_mic_mute_is_muted();
    const uint32_t code = muted ? MIC_UNMUTE_KEY : MIC_MUTE_KEY;

    LOG_DBG("mic mute: sending %s", muted ? "unmute" : "mute");

    /* A command, not a held key: press and release in one go. */
    raise_zmk_keycode_state_changed_from_encoded(code, true, event.timestamp);
    raise_zmk_keycode_state_changed_from_encoded(code, false, event.timestamp);

    zmk_mic_mute_set(!muted);

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_mic_mute_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_mic_mute_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
