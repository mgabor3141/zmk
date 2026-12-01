/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>

#include <math.h>
#include <stdlib.h>

#include <zephyr/logging/log.h>

#include <zephyr/drivers/led_strip.h>
#include <drivers/ext_power.h>

#include <zmk/rgb_underglow.h>

#include <zmk/activity.h>
#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/hid_indicators.h>
#include <zmk/keymap.h>
#include <zmk/usb.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/caps_word_state_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/central.h>
#endif
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/workqueue.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if !DT_HAS_CHOSEN(zmk_underglow)

#error "A zmk,underglow chosen node must be declared"

#endif

#define STRIP_CHOSEN DT_CHOSEN(zmk_underglow)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_CHOSEN, chain_length)

#define UNDERGLOW_INDICATORS DT_CHOSEN(zmk_underglow_indicators)
#define HAS_INDICATORS DT_NODE_EXISTS(UNDERGLOW_INDICATORS)

#define HUE_MAX 360
#define SAT_MAX 100
#define BRT_MAX 100

BUILD_ASSERT(CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN <= CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX,
             "ERROR: RGB underglow maximum brightness is less than minimum brightness");

enum rgb_underglow_effect {
    UNDERGLOW_EFFECT_SOLID,
    UNDERGLOW_EFFECT_BREATHE,
    UNDERGLOW_EFFECT_SPECTRUM,
    UNDERGLOW_EFFECT_SWIRL,
    UNDERGLOW_EFFECT_NUMBER // Used to track number of underglow effects
};

struct rgb_underglow_state {
    struct zmk_led_hsb color;
    uint8_t animation_speed;
    uint8_t current_effect;
    uint16_t animation_step;
    bool on;
    bool status_active;
    uint16_t status_animation_step;
};

static const struct device *led_strip;

static struct led_rgb pixels[STRIP_NUM_PIXELS];

#if HAS_INDICATORS
static struct led_rgb status_pixels[STRIP_NUM_PIXELS];
#endif

static struct rgb_underglow_state state;

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
static const struct device *const ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

static struct zmk_led_hsb hsb_scale_min_max(struct zmk_led_hsb hsb) {
    hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
            (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b / BRT_MAX;
    return hsb;
}

static struct zmk_led_hsb hsb_scale_zero_max(struct zmk_led_hsb hsb) {
    hsb.b = hsb.b * CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / BRT_MAX;
    return hsb;
}

static struct led_rgb hsb_to_rgb(struct zmk_led_hsb hsb) {
    float r = 0, g = 0, b = 0;

    uint8_t i = hsb.h / 60;
    float v = hsb.b / ((float)BRT_MAX);
    float s = hsb.s / ((float)SAT_MAX);
    float f = hsb.h / ((float)HUE_MAX) * 6 - i;
    float p = v * (1 - s);
    float q = v * (1 - f * s);
    float t = v * (1 - (1 - f) * s);

    switch (i % 6) {
    case 0:
        r = v;
        g = t;
        b = p;
        break;
    case 1:
        r = q;
        g = v;
        b = p;
        break;
    case 2:
        r = p;
        g = v;
        b = t;
        break;
    case 3:
        r = p;
        g = q;
        b = v;
        break;
    case 4:
        r = t;
        g = p;
        b = v;
        break;
    case 5:
        r = v;
        g = p;
        b = q;
        break;
    }

    struct led_rgb rgb = {r : r * 255, g : g * 255, b : b * 255};

    return rgb;
}

static void zmk_rgb_underglow_effect_solid(void) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = hsb_to_rgb(hsb_scale_min_max(state.color));
    }
}

static void zmk_rgb_underglow_effect_breathe(void) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        struct zmk_led_hsb hsb = state.color;
        hsb.b = abs(state.animation_step - 1200) / 12;

        pixels[i] = hsb_to_rgb(hsb_scale_zero_max(hsb));
    }

    state.animation_step += state.animation_speed * 10;

    if (state.animation_step > 2400) {
        state.animation_step = 0;
    }
}

static void zmk_rgb_underglow_effect_spectrum(void) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        struct zmk_led_hsb hsb = state.color;
        hsb.h = state.animation_step;

        pixels[i] = hsb_to_rgb(hsb_scale_min_max(hsb));
    }

    state.animation_step += state.animation_speed;
    state.animation_step = state.animation_step % HUE_MAX;
}

static void zmk_rgb_underglow_effect_swirl(void) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        struct zmk_led_hsb hsb = state.color;
        hsb.h = (HUE_MAX / STRIP_NUM_PIXELS * i + state.animation_step) % HUE_MAX;

        pixels[i] = hsb_to_rgb(hsb_scale_min_max(hsb));
    }

    state.animation_step += state.animation_speed * 2;
    state.animation_step = state.animation_step % HUE_MAX;
}

#if HAS_INDICATORS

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

static void zmk_led_battery_level(int bat_level, const uint8_t *addresses, size_t len) {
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
            status_pixels[addresses[i]] = color;
        }
    }
}

static void zmk_led_fill(struct led_rgb color, const uint8_t *addresses, size_t len) {
    for (int i = 0; i < len; i++) {
        status_pixels[addresses[i]] = color;
    }
}

#define ZMK_LED_NUMLOCK_BIT BIT(0)
#define ZMK_LED_CAPSLOCK_BIT BIT(1)
#define ZMK_LED_SCROLLLOCK_BIT BIT(2)

static int16_t zmk_led_generate_status(void) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        status_pixels[i] = (struct led_rgb){r : 0, g : 0, b : 0};
    }

    /* Battery status */
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    zmk_led_battery_level(zmk_battery_state_of_charge(), underglow_bat_lhs,
                          DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_lhs));
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t peripheral_level = 0;
    int rc = zmk_split_central_get_peripheral_battery_level(0, &peripheral_level);
    if (rc == 0) {
        zmk_led_battery_level(peripheral_level, underglow_bat_rhs,
                              DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_rhs));
    } else if (rc == -ENOTCONN) {
        zmk_led_fill(ind_red, underglow_bat_rhs, DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_rhs));
    }
#endif
#endif

    /* HID lock indicators */
    zmk_hid_indicators_t led_flags = zmk_hid_indicators_get_current_profile();
    if (led_flags & ZMK_LED_CAPSLOCK_BIT)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, capslock)] = ind_red;
    if (led_flags & ZMK_LED_NUMLOCK_BIT)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, numlock)] = ind_red;
    if (led_flags & ZMK_LED_SCROLLLOCK_BIT)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, scrolllock)] = ind_red;

    /* Layer state; pixel 0xFF marks a layer that should not show a status indicator. */
    for (uint8_t i = 0; i < DT_PROP_LEN(UNDERGLOW_INDICATORS, layer_state); i++) {
        uint8_t pixel = underglow_layer_state[i];
        if (pixel == 0xFF)
            continue;
        if (zmk_keymap_layer_active(i))
            status_pixels[pixel] = ind_magenta;
    }

    /* BLE profile and USB status */
    struct zmk_endpoint_instance active_endpoint = zmk_endpoint_get_selected();

    if (active_endpoint.transport == ZMK_TRANSPORT_NONE)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, output_fallback)] = ind_red;

#if IS_ENABLED(CONFIG_ZMK_BLE)
    int active_ble_profile_index = zmk_ble_active_profile_index();
    for (uint8_t i = 0;
         i < MIN(ZMK_BLE_PROFILE_COUNT, DT_PROP_LEN(UNDERGLOW_INDICATORS, ble_state)); i++) {
        int ble_pixel = underglow_ble_state[i];
        bool connected = zmk_ble_profile_is_connected(i);
        bool open = zmk_ble_profile_is_open(i);
        if (connected && active_endpoint.transport == ZMK_TRANSPORT_BLE &&
            active_ble_profile_index == i) {
            status_pixels[ble_pixel] = ind_white; /* connected + active */
        } else if (connected) {
            status_pixels[ble_pixel] = ind_dull_green; /* connected */
        } else if (!open) {
            status_pixels[ble_pixel] = ind_red; /* paired but not connected */
        } else {
            status_pixels[ble_pixel] = ind_lilac; /* unused / open */
        }
    }
#endif

    enum zmk_usb_conn_state usb_state = zmk_usb_get_conn_state();
    if (usb_state == ZMK_USB_CONN_HID && active_endpoint.transport == ZMK_TRANSPORT_USB) {
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_white;
    } else if (usb_state == ZMK_USB_CONN_HID) {
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_dull_green;
    } else if (usb_state == ZMK_USB_CONN_POWERED) {
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_red;
    } else if (usb_state == ZMK_USB_CONN_NONE) {
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = ind_lilac;
    }

    /* Compute fade blend factor (0..256): fade in over 500ms, hold, fade out over 2s */
    int16_t blend = 256;
    if (state.status_animation_step < (500 / 25)) {
        blend = ((state.status_animation_step * 256) / (500 / 25));
    } else if (state.status_animation_step > (8000 / 25)) {
        blend = 256 - (((state.status_animation_step - (8000 / 25)) * 256) / (2000 / 25));
    }
    if (blend < 0)
        blend = 0;
    if (blend > 256)
        blend = 256;

    return blend;
}

#else /* !HAS_INDICATORS */

int zmk_rgb_underglow_status(void) { return 0; }

#endif /* HAS_INDICATORS */

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS) &&                                       \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

struct key_indicator {
    uint8_t pixel;
    struct led_rgb color;
};

struct layer_indicator_set {
    uint8_t layer;
    const struct key_indicator *indicators;
    uint8_t count;
};

/* TODO: make configurable via DTS */
#define BRT CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX
#define DIM (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / 4)

static const struct key_indicator caps_word_indicators[] = {
    {.pixel = 2, .color = {.r = BRT, .g = 0, .b = 0}}, /* LH T3 red */
};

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

static const struct layer_indicator_set layer_indicator_sets[] = {
    {.layer = 1,
     .indicators = nav_indicators, /* Nav */
     .count = ARRAY_SIZE(nav_indicators)},
    {.layer = 4,
     .indicators = gaming_indicators, /* Gaming */
     .count = ARRAY_SIZE(gaming_indicators)},
};

static bool layer_indicators_active = false;
static bool caps_word_active = false;

static void zmk_rgb_underglow_apply_layer_indicators(void) {
    if (caps_word_active) {
        for (int i = 0; i < ARRAY_SIZE(caps_word_indicators); i++) {
            pixels[caps_word_indicators[i].pixel] = caps_word_indicators[i].color;
        }
    }
    for (int s = 0; s < ARRAY_SIZE(layer_indicator_sets); s++) {
        if (zmk_keymap_layer_active(layer_indicator_sets[s].layer)) {
            for (int i = 0; i < layer_indicator_sets[s].count; i++) {
                pixels[layer_indicator_sets[s].indicators[i].pixel] =
                    layer_indicator_sets[s].indicators[i].color;
            }
        }
    }
}

#endif /* CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS */

static void zmk_rgb_underglow_tick(struct k_work *work) {
    if (state.on) {
        switch (state.current_effect) {
        case UNDERGLOW_EFFECT_SOLID:
            zmk_rgb_underglow_effect_solid();
            break;
        case UNDERGLOW_EFFECT_BREATHE:
            zmk_rgb_underglow_effect_breathe();
            break;
        case UNDERGLOW_EFFECT_SPECTRUM:
            zmk_rgb_underglow_effect_spectrum();
            break;
        case UNDERGLOW_EFFECT_SWIRL:
            zmk_rgb_underglow_effect_swirl();
            break;
        }
    } else {
        /* Underglow is off; clear pixels so status blends over black */
        memset(pixels, 0, sizeof(pixels));
    }

    /* Per-key layer indicators (LH/central only) */
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS) &&                                       \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
    zmk_rgb_underglow_apply_layer_indicators();
#endif

    /* Blend status overlay if active */
#if HAS_INDICATORS
    if (state.status_active) {
        int16_t blend = zmk_led_generate_status();
        int16_t blend_inv = 256 - blend;
        for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
            if (blend >= 256) {
                pixels[i] = status_pixels[i];
            } else if (blend > 0) {
                pixels[i].r =
                    ((status_pixels[i].r * blend) >> 8) + ((pixels[i].r * blend_inv) >> 8);
                pixels[i].g =
                    ((status_pixels[i].g * blend) >> 8) + ((pixels[i].g * blend_inv) >> 8);
                pixels[i].b =
                    ((status_pixels[i].b * blend) >> 8) + ((pixels[i].b * blend_inv) >> 8);
            }
        }
    }
#endif

    int err = led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("Failed to update the RGB strip (%d)", err);
    }
}

K_WORK_DEFINE(underglow_tick_work, zmk_rgb_underglow_tick);

static void zmk_rgb_underglow_tick_handler(struct k_timer *timer) {
    bool indicators_on = false;
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS) &&                                       \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
    indicators_on = layer_indicators_active;
#endif
    if (!state.on && !state.status_active && !indicators_on) {
        return;
    }

    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

K_TIMER_DEFINE(underglow_tick, zmk_rgb_underglow_tick_handler, NULL);

#if IS_ENABLED(CONFIG_SETTINGS)
static int rgb_settings_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    const char *next;
    int rc;

    if (settings_name_steq(name, "state", &next) && !next) {
        if (len != sizeof(state)) {
            return -EINVAL;
        }

        rc = read_cb(cb_arg, &state, sizeof(state));
        if (rc >= 0) {
            if (state.on) {
                k_timer_start(&underglow_tick, K_NO_WAIT, K_MSEC(50));
            }

            return 0;
        }

        return rc;
    }

    return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(rgb_underglow, "rgb/underglow", NULL, rgb_settings_set, NULL, NULL);

static void zmk_rgb_underglow_save_state_work(struct k_work *_work) {
    settings_save_one("rgb/underglow/state", &state, sizeof(state));
}

static struct k_work_delayable underglow_save_work;
#endif

static int zmk_rgb_underglow_init(void) {
    led_strip = DEVICE_DT_GET(STRIP_CHOSEN);

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    if (!device_is_ready(ext_power)) {
        LOG_ERR("External power device \"%s\" is not ready", ext_power->name);
        return -ENODEV;
    }
#endif

    state = (struct rgb_underglow_state){
        color : {
            h : CONFIG_ZMK_RGB_UNDERGLOW_HUE_START,
            s : CONFIG_ZMK_RGB_UNDERGLOW_SAT_START,
            b : CONFIG_ZMK_RGB_UNDERGLOW_BRT_START,
        },
        animation_speed : CONFIG_ZMK_RGB_UNDERGLOW_SPD_START,
        current_effect : CONFIG_ZMK_RGB_UNDERGLOW_EFF_START,
        animation_step : 0,
        on : IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_ON_START)
    };

#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_init_delayable(&underglow_save_work, zmk_rgb_underglow_save_state_work);
#endif

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
    state.on = zmk_usb_is_powered();
#endif

    if (state.on) {
        k_timer_start(&underglow_tick, K_NO_WAIT, K_MSEC(50));
    }

    return 0;
}

int zmk_rgb_underglow_save_state(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    int ret = k_work_reschedule(&underglow_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    return MIN(ret, 0);
#else
    return 0;
#endif
}

int zmk_rgb_underglow_get_state(bool *on_off) {
    if (!led_strip)
        return -ENODEV;

    *on_off = state.on;
    return 0;
}

int zmk_rgb_underglow_on(void) {
    if (!led_strip)
        return -ENODEV;

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    if (ext_power != NULL) {
        int rc = ext_power_enable(ext_power);
        if (rc != 0) {
            LOG_ERR("Unable to enable EXT_POWER: %d", rc);
        }
    }
#endif

    state.on = true;
    state.animation_step = 0;
    k_timer_start(&underglow_tick, K_NO_WAIT, K_MSEC(50));

    return zmk_rgb_underglow_save_state();
}

static void zmk_rgb_underglow_off_handler(struct k_work *work) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = (struct led_rgb){r : 0, g : 0, b : 0};
    }

    led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
}

K_WORK_DEFINE(underglow_off_work, zmk_rgb_underglow_off_handler);

int zmk_rgb_underglow_off(void) {
    if (!led_strip)
        return -ENODEV;

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    if (ext_power != NULL) {
        int rc = ext_power_disable(ext_power);
        if (rc != 0) {
            LOG_ERR("Unable to disable EXT_POWER: %d", rc);
        }
    }
#endif

    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_off_work);

    k_timer_stop(&underglow_tick);
    state.on = false;

    return zmk_rgb_underglow_save_state();
}

#if HAS_INDICATORS

static void zmk_rgb_underglow_status_tick(struct k_timer *timer) {
    if (!state.status_active)
        return;
    state.status_animation_step++;
    if (state.status_animation_step > (10000 / 25)) {
        state.status_active = false;
        k_timer_stop(timer);
        /* If underglow was off, stop the tick and power down */
        if (!state.on) {
            k_timer_stop(&underglow_tick);
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
            if (ext_power != NULL) {
                ext_power_disable(ext_power);
            }
#endif
        }
    }
    /* Reuse the normal underglow tick to render the blended output */
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

K_TIMER_DEFINE(underglow_status_tick, zmk_rgb_underglow_status_tick, NULL);

int zmk_rgb_underglow_status(void) {
    if (!state.status_active) {
        state.status_animation_step = 0;
    } else {
        /* Re-triggered while already showing: reset to fully visible */
        if (state.status_animation_step > (500 / 25)) {
            state.status_animation_step = 500 / 25;
        }
    }
    state.status_active = true;

    /* Ensure the underglow is running so the tick renders the status */
    if (!state.on) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
        if (ext_power != NULL) {
            ext_power_enable(ext_power);
        }
#endif
        k_timer_start(&underglow_tick, K_NO_WAIT, K_MSEC(50));
    }

    k_timer_start(&underglow_status_tick, K_NO_WAIT, K_MSEC(25));

    return 0;
}

#endif /* HAS_INDICATORS */

int zmk_rgb_underglow_calc_effect(int direction) {
    return (state.current_effect + UNDERGLOW_EFFECT_NUMBER + direction) % UNDERGLOW_EFFECT_NUMBER;
}

int zmk_rgb_underglow_select_effect(int effect) {
    if (!led_strip)
        return -ENODEV;

    if (effect < 0 || effect >= UNDERGLOW_EFFECT_NUMBER) {
        return -EINVAL;
    }

    state.current_effect = effect;
    state.animation_step = 0;

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_cycle_effect(int direction) {
    return zmk_rgb_underglow_select_effect(zmk_rgb_underglow_calc_effect(direction));
}

int zmk_rgb_underglow_toggle(void) {
    return state.on ? zmk_rgb_underglow_off() : zmk_rgb_underglow_on();
}

int zmk_rgb_underglow_set_hsb(struct zmk_led_hsb color) {
    if (color.h > HUE_MAX || color.s > SAT_MAX || color.b > BRT_MAX) {
        return -ENOTSUP;
    }

    state.color = color;

    return 0;
}

struct zmk_led_hsb zmk_rgb_underglow_calc_hue(int direction) {
    struct zmk_led_hsb color = state.color;

    color.h += HUE_MAX + (direction * CONFIG_ZMK_RGB_UNDERGLOW_HUE_STEP);
    color.h %= HUE_MAX;

    return color;
}

struct zmk_led_hsb zmk_rgb_underglow_calc_sat(int direction) {
    struct zmk_led_hsb color = state.color;

    int s = color.s + (direction * CONFIG_ZMK_RGB_UNDERGLOW_SAT_STEP);
    if (s < 0) {
        s = 0;
    } else if (s > SAT_MAX) {
        s = SAT_MAX;
    }
    color.s = s;

    return color;
}

struct zmk_led_hsb zmk_rgb_underglow_calc_brt(int direction) {
    struct zmk_led_hsb color = state.color;

    int b = color.b + (direction * CONFIG_ZMK_RGB_UNDERGLOW_BRT_STEP);
    color.b = CLAMP(b, 0, BRT_MAX);

    return color;
}

int zmk_rgb_underglow_change_hue(int direction) {
    if (!led_strip)
        return -ENODEV;

    state.color = zmk_rgb_underglow_calc_hue(direction);

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_change_sat(int direction) {
    if (!led_strip)
        return -ENODEV;

    state.color = zmk_rgb_underglow_calc_sat(direction);

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_change_brt(int direction) {
    if (!led_strip)
        return -ENODEV;

    state.color = zmk_rgb_underglow_calc_brt(direction);

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_change_spd(int direction) {
    if (!led_strip)
        return -ENODEV;

    if (state.animation_speed == 1 && direction < 0) {
        return 0;
    }

    state.animation_speed += direction;

    if (state.animation_speed > 5) {
        state.animation_speed = 5;
    }

    return zmk_rgb_underglow_save_state();
}

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE) ||                                          \
    IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
struct rgb_underglow_sleep_state {
    bool is_awake;
    bool rgb_state_before_sleeping;
};

static int rgb_underglow_auto_state(bool target_wake_state) {
    static struct rgb_underglow_sleep_state sleep_state = {
        is_awake : true,
        rgb_state_before_sleeping : false
    };

    // wake up event while awake, or sleep event while sleeping -> no-op
    if (target_wake_state == sleep_state.is_awake) {
        return 0;
    }
    sleep_state.is_awake = target_wake_state;

    if (sleep_state.is_awake) {
        if (sleep_state.rgb_state_before_sleeping) {
            return zmk_rgb_underglow_on();
        } else {
            return zmk_rgb_underglow_off();
        }
    } else {
        sleep_state.rgb_state_before_sleeping = state.on;
        return zmk_rgb_underglow_off();
    }
}

static int rgb_underglow_event_listener(const zmk_event_t *eh) {

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE)
    if (as_zmk_activity_state_changed(eh)) {
        return rgb_underglow_auto_state(zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE);
    }
#endif

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
    if (as_zmk_usb_conn_state_changed(eh)) {
        return rgb_underglow_auto_state(zmk_usb_is_powered());
    }
#endif

    return -ENOTSUP;
}

ZMK_LISTENER(rgb_underglow, rgb_underglow_event_listener);
#endif // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE) ||
       // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE)
ZMK_SUBSCRIPTION(rgb_underglow, zmk_activity_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
ZMK_SUBSCRIPTION(rgb_underglow, zmk_usb_conn_state_changed);
#endif

SYS_INIT(zmk_rgb_underglow_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS) &&                                       \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

static void rgb_underglow_update_indicators(bool any_active) {
    if (any_active && !layer_indicators_active) {
        layer_indicators_active = true;
        if (!state.on) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
            if (ext_power != NULL) {
                ext_power_enable(ext_power);
            }
#endif
            k_timer_start(&underglow_tick, K_NO_WAIT, K_MSEC(50));
        }
    } else if (!any_active && layer_indicators_active) {
        layer_indicators_active = false;
        if (!state.on && !state.status_active) {
            k_timer_stop(&underglow_tick);
            memset(pixels, 0, sizeof(pixels));
            led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
            if (ext_power != NULL) {
                ext_power_disable(ext_power);
            }
#endif
        }
    }
}

static bool any_indicator_active(void) {
    if (caps_word_active)
        return true;
    for (int s = 0; s < ARRAY_SIZE(layer_indicator_sets); s++) {
        if (zmk_keymap_layer_active(layer_indicator_sets[s].layer))
            return true;
    }
    return false;
}

static int rgb_underglow_indicator_listener(const zmk_event_t *eh) {
    struct zmk_caps_word_state_changed *cw_ev = as_zmk_caps_word_state_changed(eh);
    if (cw_ev) {
        caps_word_active = cw_ev->state;
    }
    rgb_underglow_update_indicators(any_indicator_active());
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_layer_ind, rgb_underglow_indicator_listener);
ZMK_SUBSCRIPTION(rgb_layer_ind, zmk_caps_word_state_changed);
ZMK_SUBSCRIPTION(rgb_layer_ind, zmk_layer_state_changed);

#endif /* CONFIG_ZMK_RGB_UNDERGLOW_LAYER_INDICATORS */
