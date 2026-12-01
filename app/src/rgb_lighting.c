/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Lighting layer for the Go60: per-key layer hints, the held status picture
 * (shown while the configured layer is held, e.g. Magic) and the strip power
 * policy.
 *
 * Two rules keep this simple:
 *  - only this file turns the strip on/off and decides whether it is lit;
 *  - the frame is rendered on demand (events), and a timer runs only while an
 *    animated effect is active, never for static hints or the held picture.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <drivers/ext_power.h>

#include <zmk/activity.h>
#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/hid_indicators.h>
#include <zmk/keymap.h>
#include <zmk/rgb_lighting.h>
#include <zmk/usb.h>
#include <zmk/workqueue.h>

#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/caps_word_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/layer_state_changed.h>
#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
#include <zmk/events/split_layer_state_changed.h>
#endif
#include <zmk/events/usb_conn_state_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/central.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if !DT_HAS_CHOSEN(zmk_underglow)
#error "A zmk,underglow chosen node must be declared"
#endif

#define STRIP_CHOSEN DT_CHOSEN(zmk_underglow)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_CHOSEN, chain_length)

#define UNDERGLOW_INDICATORS DT_CHOSEN(zmk_underglow_indicators)
#define HAS_INDICATORS DT_NODE_EXISTS(UNDERGLOW_INDICATORS)

/* Layer whose activation shows the status picture; 0xFF disables it. */
#if HAS_INDICATORS
#define STATUS_LAYER ((int)DT_PROP(UNDERGLOW_INDICATORS, status_layer))
#else
#define STATUS_LAYER 0xFF
#endif

/* HID lock bits, as used by the upstream status code. */
#define ZMK_LED_NUMLOCK_BIT BIT(0)
#define ZMK_LED_CAPSLOCK_BIT BIT(1)
#define ZMK_LED_SCROLLLOCK_BIT BIT(2)

#define ANIM_INTERVAL_MS 50

static const struct device *const led_strip = DEVICE_DT_GET(STRIP_CHOSEN);

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
static const struct device *const ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

/* The layer/caps-word/endpoint events only exist in the central image (see the
 * guard around keymap.c in app/CMakeLists.txt); hints and the status picture
 * need keymap layer state, so they live there too. */
#define LAYER_FEATURES (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

/* A peripheral has no keymap: it gets the layer state from the central over the
 * split link (CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE), which is what lets the
 * right half show hints too. */
#define LAYER_STATE_AVAILABLE (LAYER_FEATURES || IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE))

static bool output_on;      /* strip is powered and being driven */
static bool render_pending; /* a render work item is queued */

#if LAYER_FEATURES
static bool caps_word_on;
#endif

#if LAYER_FEATURES
static bool layer_active(uint8_t layer) { return zmk_keymap_layer_active(layer); }
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
static uint32_t split_layer_state;
static bool layer_active(uint8_t layer) { return (split_layer_state & BIT(layer)) != 0; }
#else
static bool layer_active(uint8_t layer) { ARG_UNUSED(layer); return false; }
#endif

static void render_now(void);

static void render_work_cb(struct k_work *work) {
    render_pending = false;
    render_now();
}

static K_WORK_DEFINE(render_work, render_work_cb);

static void anim_work_cb(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(anim_work, anim_work_cb);

static void anim_work_cb(struct k_work *work) { render_now(); }

static void request_render(void) {
    if (!render_pending) {
        render_pending = true;
        k_work_submit(&render_work);
    }
}

/* ---- sources ---- */

#if LAYER_STATE_AVAILABLE && IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS)

struct key_indicator {
    uint8_t pixel;
    struct led_rgb color;
};

struct layer_indicator_set {
    uint8_t layer;
    const struct key_indicator *indicators;
    uint8_t count;
};

#define BRT CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX
#define DIM (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / 4)

#if LAYER_FEATURES
static const struct key_indicator caps_word_indicators[] = {
    {.pixel = 2, .color = {.r = BRT, .g = 0, .b = 0}}, /* LH T3 red */
};
#endif

/*
 * Go60 LH LED pixel indices          Go60 RH LED pixel indices
 *   26 22 17 12  7  3                 3  7 12 17 22 26
 *   27 23 18 13  8  4                 4  8 13 18 23 27
 *   28 24 19 14  9  5                 5  9 14 19 24 28
 *   29 25 20 15 10  6                 6 10 15 20 25 29
 *         21 16 11   0 1 2                  11 16 21   2 1 0
 *
 * The numbering runs from the outside in on both halves, but each half has its
 * own tables because the same layer puts different keys on each one.
 */

#if DT_NODE_HAS_COMPAT(DT_ROOT, go60_rh)

/* Nav: the keypad block; the arrows are on the left half. */
static const struct key_indicator nav_indicators[] = {
    {.pixel = 8, .color = {.r = DIM, .g = DIM / 2, .b = 0}},  /* KP_N7      (C2R2) */
    {.pixel = 13, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N8      (C3R2) */
    {.pixel = 18, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N9      (C4R2) */
    {.pixel = 23, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_MINUS   (C5R2) */
    {.pixel = 9, .color = {.r = DIM, .g = DIM / 2, .b = 0}},  /* KP_N4      (C2R3) */
    {.pixel = 14, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N5      (C3R3) */
    {.pixel = 19, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N6      (C4R3) */
    {.pixel = 24, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_PLUS    (C5R3) */
    {.pixel = 10, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N1      (C2R4) */
    {.pixel = 15, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N2      (C3R4) */
    {.pixel = 20, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N3      (C4R4) */
    {.pixel = 25, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_ENTER   (C5R4) */
    {.pixel = 11, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N0 */
    {.pixel = 16, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_N0 */
    {.pixel = 21, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* KP_DOT */
};

#define FUNC_ROW1_COLOR {.r = (DIM * 31) / 100, .g = (DIM * 76) / 100, .b = DIM}
#define FUNC_ROW2_COLOR {.r = (DIM * 51) / 100, .g = (DIM * 78) / 100, .b = (DIM * 52) / 100}

/* Function: F6-F10 on the first row, F16-F20 on the second. Both rows start at
 * the outer column, the last key of the row being a transparent one. */
static const struct key_indicator function_indicators[] = {
    {.pixel = 3, .color = FUNC_ROW1_COLOR},  /* F6  (C1R1) */
    {.pixel = 7, .color = FUNC_ROW1_COLOR},  /* F7  (C2R1) */
    {.pixel = 12, .color = FUNC_ROW1_COLOR}, /* F8  (C3R1) */
    {.pixel = 17, .color = FUNC_ROW1_COLOR}, /* F9  (C4R1) */
    {.pixel = 22, .color = FUNC_ROW1_COLOR}, /* F10 (C5R1) */
    {.pixel = 4, .color = FUNC_ROW2_COLOR},  /* F16 (C1R2) */
    {.pixel = 8, .color = FUNC_ROW2_COLOR},  /* F17 (C2R2) */
    {.pixel = 13, .color = FUNC_ROW2_COLOR}, /* F18 (C3R2) */
    {.pixel = 18, .color = FUNC_ROW2_COLOR}, /* F19 (C4R2) */
    {.pixel = 23, .color = FUNC_ROW2_COLOR}, /* F20 (C5R2) */
};

static const struct layer_indicator_set layer_indicator_sets[] = {
    {.layer = 1, .indicators = nav_indicators, .count = ARRAY_SIZE(nav_indicators)},
    {.layer = 3, .indicators = function_indicators, .count = ARRAY_SIZE(function_indicators)},
};

#else /* left half */

static const struct key_indicator nav_indicators[] = {
    {.pixel = 13, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* UP    (C3R2) */
    {.pixel = 24, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* HOME  (C5R3) */
    {.pixel = 19, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* LEFT  (C4R3) */
    {.pixel = 14, .color = {.r = DIM, .g = DIM / 2, .b = 0}}, /* DOWN  (C3R3) */
    {.pixel = 9, .color = {.r = DIM, .g = DIM / 2, .b = 0}},  /* RIGHT (C2R3) */
    {.pixel = 5, .color = {.r = DIM, .g = DIM / 2, .b = 0}},  /* END   (C1R3) */
};

static const struct key_indicator gaming_indicators[] = {
    {.pixel = 13, .color = {.r = 0, .g = DIM, .b = DIM}}, /* E (C3R2) */
    {.pixel = 19, .color = {.r = 0, .g = DIM, .b = DIM}}, /* S (C4R3) */
    {.pixel = 14, .color = {.r = 0, .g = DIM, .b = DIM}}, /* D (C3R3) */
    {.pixel = 9, .color = {.r = 0, .g = DIM, .b = DIM}},  /* F (C2R3) */
};

/* Function layer: one hue per row of F-keys. Colours are fractions of DIM so
 * they track BRT_MAX. */
#define FUNC_ROW1_COLOR                                                                            \
    {.r = (DIM * 31) / 100, .g = (DIM * 76) / 100, .b = DIM} /* sky blue  #4FC3F7 */
#define FUNC_ROW2_COLOR                                                                            \
    {.r = (DIM * 51) / 100, .g = (DIM * 78) / 100, .b = (DIM * 52) / 100} /* sage green #81C784 */
#define FUNC_ROW3_COLOR                                                                            \
    {.r = (DIM * 73) / 100, .g = (DIM * 41) / 100, .b = (DIM * 78) / 100} /* orchid    #BA68C8 */

static const struct key_indicator function_indicators[] = {
    /* F1-F5: top row, C5R1..C1R1 */
    {.pixel = 22, .color = FUNC_ROW1_COLOR},
    {.pixel = 17, .color = FUNC_ROW1_COLOR},
    {.pixel = 12, .color = FUNC_ROW1_COLOR},
    {.pixel = 7, .color = FUNC_ROW1_COLOR},
    {.pixel = 3, .color = FUNC_ROW1_COLOR},
    /* F11-F15: second row, C5R2..C1R2 */
    {.pixel = 23, .color = FUNC_ROW2_COLOR},
    {.pixel = 18, .color = FUNC_ROW2_COLOR},
    {.pixel = 13, .color = FUNC_ROW2_COLOR},
    {.pixel = 8, .color = FUNC_ROW2_COLOR},
    {.pixel = 4, .color = FUNC_ROW2_COLOR},
    /* F21-F24: third row, C5R3..C2R3 */
    {.pixel = 24, .color = FUNC_ROW3_COLOR},
    {.pixel = 19, .color = FUNC_ROW3_COLOR},
    {.pixel = 14, .color = FUNC_ROW3_COLOR},
    {.pixel = 9, .color = FUNC_ROW3_COLOR},
};

static const struct layer_indicator_set layer_indicator_sets[] = {
    {.layer = 1, .indicators = nav_indicators, .count = ARRAY_SIZE(nav_indicators)},
    {.layer = 3, .indicators = function_indicators, .count = ARRAY_SIZE(function_indicators)},
    {.layer = 4, .indicators = gaming_indicators, .count = ARRAY_SIZE(gaming_indicators)},
};

#endif /* half */

static bool hints_wanted(void) {
#if LAYER_FEATURES
    if (caps_word_on) {
        return true;
    }
#endif
    for (int s = 0; s < ARRAY_SIZE(layer_indicator_sets); s++) {
        if (layer_active(layer_indicator_sets[s].layer)) {
            return true;
        }
    }
    return false;
}

static void compose_hints(struct led_rgb *frame) {
#if LAYER_FEATURES
    if (caps_word_on) {
        for (int i = 0; i < ARRAY_SIZE(caps_word_indicators); i++) {
            frame[caps_word_indicators[i].pixel] = caps_word_indicators[i].color;
        }
    }
#endif
    for (int s = 0; s < ARRAY_SIZE(layer_indicator_sets); s++) {
        if (!layer_active(layer_indicator_sets[s].layer)) {
            continue;
        }
        for (int i = 0; i < layer_indicator_sets[s].count; i++) {
            frame[layer_indicator_sets[s].indicators[i].pixel] =
                layer_indicator_sets[s].indicators[i].color;
        }
    }
}

#else /* hints unavailable on this image */

static bool hints_wanted(void) { return false; }
static void compose_hints(struct led_rgb *frame) { ARG_UNUSED(frame); }

#endif

#if LAYER_FEATURES && HAS_INDICATORS

#define HEXRGB(R, G, B)                                                                            \
    ((struct led_rgb){                                                                             \
        r : (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX * (R)) / 0xff,                                       \
        g : (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX * (G)) / 0xff,                                       \
        b : (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX * (B)) / 0xff                                        \
    })

static const struct led_rgb ind_red = HEXRGB(0xff, 0x00, 0x00);
static const struct led_rgb ind_yellow = HEXRGB(0xff, 0xff, 0x00);
static const struct led_rgb ind_green = HEXRGB(0x00, 0xff, 0x00);
static const struct led_rgb ind_dull_green = HEXRGB(0x00, 0xff, 0x68);
static const struct led_rgb ind_magenta = HEXRGB(0xff, 0x00, 0xff);
static const struct led_rgb ind_white = HEXRGB(0xff, 0xff, 0xff);
static const struct led_rgb ind_lilac = HEXRGB(0x6b, 0x1f, 0xce);

static const uint8_t underglow_layer_state[] = DT_PROP(UNDERGLOW_INDICATORS, layer_state);
static const uint8_t underglow_ble_state[] = DT_PROP(UNDERGLOW_INDICATORS, ble_state);
static const uint8_t underglow_bat_lhs[] = DT_PROP(UNDERGLOW_INDICATORS, bat_lhs);
static const uint8_t underglow_bat_rhs[] = DT_PROP(UNDERGLOW_INDICATORS, bat_rhs);

static void fill_battery(int bat_level, const uint8_t *addresses, size_t len,
                         struct led_rgb *frame) {
    struct led_rgb color;
    if (bat_level > 40) {
        color = ind_green;
    } else if (bat_level > 20) {
        color = ind_yellow;
    } else {
        color = ind_red;
    }
    for (int i = 0; i < len; i++) {
        int min_level = (i * 100) / (len - 1);
        if (bat_level >= min_level) {
            frame[addresses[i]] = color;
        }
    }
}

static size_t build_status(struct led_rgb *frame) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        frame[i] = (struct led_rgb){r : 0, g : 0, b : 0};
    }

    /* Battery status */
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    fill_battery(zmk_battery_state_of_charge(), underglow_bat_lhs,
                 DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_lhs), frame);
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t peripheral_level = 0;
    int rc = zmk_split_central_get_peripheral_battery_level(0, &peripheral_level);
    if (rc == 0) {
        fill_battery(peripheral_level, underglow_bat_rhs,
                     DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_rhs), frame);
    } else if (rc == -ENOTCONN) {
        for (int i = 0; i < DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_rhs); i++) {
            frame[underglow_bat_rhs[i]] = ind_red;
        }
    }
#endif
#endif

    /* HID lock indicators */
    zmk_hid_indicators_t led_flags = zmk_hid_indicators_get_current_profile();
    if (led_flags & ZMK_LED_CAPSLOCK_BIT) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, capslock)] = ind_red;
    }
    if (led_flags & ZMK_LED_NUMLOCK_BIT) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, numlock)] = ind_red;
    }
    if (led_flags & ZMK_LED_SCROLLLOCK_BIT) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, scrolllock)] = ind_red;
    }

    /* Active layers, one pixel per layer ordinal. */
    for (uint8_t i = 0; i < DT_PROP_LEN(UNDERGLOW_INDICATORS, layer_state); i++) {
        uint8_t pixel = underglow_layer_state[i];
        if (pixel == 0xFF) {
            continue;
        }
        if (zmk_keymap_layer_active(i)) {
            frame[pixel] = ind_magenta;
        }
    }

    /* BLE profile and USB status */
    struct zmk_endpoint_instance active_endpoint = zmk_endpoint_get_selected();

    if (active_endpoint.transport == ZMK_TRANSPORT_NONE) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, output_fallback)] = ind_red;
    }

#if IS_ENABLED(CONFIG_ZMK_BLE)
    int active_ble_profile_index = zmk_ble_active_profile_index();
    for (uint8_t i = 0;
         i < MIN(ZMK_BLE_PROFILE_COUNT, DT_PROP_LEN(UNDERGLOW_INDICATORS, ble_state)); i++) {
        int ble_pixel = underglow_ble_state[i];
        bool connected = zmk_ble_profile_is_connected(i);
        bool open = zmk_ble_profile_is_open(i);
        if (connected && active_endpoint.transport == ZMK_TRANSPORT_BLE &&
            active_ble_profile_index == i) {
            frame[ble_pixel] = ind_white;
        } else if (connected) {
            frame[ble_pixel] = ind_dull_green;
        } else if (!open) {
            frame[ble_pixel] = ind_red;
        } else {
            frame[ble_pixel] = ind_lilac;
        }
    }
#endif

    enum zmk_usb_conn_state usb_state = zmk_usb_get_conn_state();
    if (usb_state == ZMK_USB_CONN_HID && active_endpoint.transport == ZMK_TRANSPORT_USB) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_white;
    } else if (usb_state == ZMK_USB_CONN_HID) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_dull_green;
    } else if (usb_state == ZMK_USB_CONN_POWERED) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_red;
    } else if (usb_state == ZMK_USB_CONN_NONE) {
        frame[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_lilac;
    }

    return STRIP_NUM_PIXELS;
}

static bool status_held(void) {
    int layer = STATUS_LAYER;
    if (layer < 0 || layer >= 32) {
        return false;
    }
    return zmk_keymap_layer_active((uint8_t)layer);
}

#else /* !HAS_INDICATORS */

static size_t build_status(struct led_rgb *frame) {
    ARG_UNUSED(frame);
    return 0;
}
static bool status_held(void) { return false; }

#endif /* HAS_INDICATORS */

/* ---- power policy ---- */

static bool usb_powered(void) {
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    return zmk_usb_is_powered();
#else
    return false;
#endif
}

static bool lighting_allowed(void) {
    switch (zmk_activity_get_state()) {
    case ZMK_ACTIVITY_ACTIVE:
        return true;
    case ZMK_ACTIVITY_IDLE:
        /* On USB the keyboard does not deep sleep, so keep the lights up. */
        return usb_powered();
    case ZMK_ACTIVITY_SLEEP:
    default:
        return false;
    }
}

static bool lighting_wanted(void) {
    return zmk_rgb_underglow_is_on() || hints_wanted() || status_held();
}

static bool lit(void) { return lighting_allowed() && lighting_wanted(); }

static void set_output(bool on) {
    if (on == output_on) {
        return;
    }
    if (on) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
        if (device_is_ready(ext_power)) {
            int rc = ext_power_enable(ext_power);
            if (rc != 0) {
                LOG_ERR("Unable to enable EXT_POWER: %d", rc);
            }
        }
#endif
    } else {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
        if (device_is_ready(ext_power)) {
            ext_power_disable(ext_power);
        }
#endif
    }
    output_on = on;
}

static void write_frame(const struct led_rgb *frame) {
    int err = led_strip_update_rgb(led_strip, (struct led_rgb *)frame, STRIP_NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("Failed to update the RGB strip (%d)", err);
    }
}

static void render_now(void) {
    struct led_rgb *frame = zmk_rgb_underglow_frame();

    if (!lit()) {
        k_work_cancel_delayable(&anim_work);
        if (output_on) {
            memset(frame, 0, sizeof(struct led_rgb) * STRIP_NUM_PIXELS);
            write_frame(frame);
            set_output(false);
        }
        return;
    }

    set_output(true);

    if (zmk_rgb_underglow_is_on()) {
        zmk_rgb_underglow_advance_effect();
    } else {
        memset(frame, 0, sizeof(struct led_rgb) * STRIP_NUM_PIXELS);
    }

    compose_hints(frame);

    if (status_held()) {
        build_status(frame);
    }

    write_frame(frame);

    if (zmk_rgb_underglow_is_on() && zmk_rgb_underglow_effect_animated()) {
        k_work_reschedule(&anim_work, K_MSEC(ANIM_INTERVAL_MS));
    } else {
        k_work_cancel_delayable(&anim_work);
    }
}

void zmk_rgb_lighting_update(void) { request_render(); }

/* ---- events ---- */

static int lighting_event_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
#if LAYER_FEATURES
    if (as_zmk_caps_word_state_changed(eh)) {
        caps_word_on = as_zmk_caps_word_state_changed(eh)->state;
    }
#endif
    request_render();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_lighting, lighting_event_listener);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_activity_state_changed);
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
ZMK_SUBSCRIPTION(rgb_lighting, zmk_usb_conn_state_changed);
#endif
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
ZMK_SUBSCRIPTION(rgb_lighting, zmk_battery_state_changed);
#endif
#if LAYER_FEATURES
ZMK_SUBSCRIPTION(rgb_lighting, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_caps_word_state_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_endpoint_changed);
#endif

#if !LAYER_FEATURES && IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)

static int split_layer_state_listener(const zmk_event_t *eh) {
    const struct zmk_split_layer_state_changed *ev = as_zmk_split_layer_state_changed(eh);
    if (ev && ev->layer_state != split_layer_state) {
        split_layer_state = ev->layer_state;
        request_render();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_lighting_split_layer_state, split_layer_state_listener);
ZMK_SUBSCRIPTION(rgb_lighting_split_layer_state, zmk_split_layer_state_changed);

#endif

static int zmk_rgb_lighting_init(void) {
    if (!device_is_ready(led_strip)) {
        LOG_ERR("LED strip device is not ready");
        return -ENODEV;
    }
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    if (!device_is_ready(ext_power)) {
        LOG_ERR("External power device is not ready");
        return -ENODEV;
    }
#endif
    request_render();
    return 0;
}

SYS_INIT(zmk_rgb_lighting_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
