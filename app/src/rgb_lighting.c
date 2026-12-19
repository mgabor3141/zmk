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
 * Rules kept here:
 *  - only this file turns the strip on/off and decides whether it is lit;
 *  - frames render on events (and on a 1 s timer for the hint gate), never on a
 *    free-running animation unless an animated effect is active;
 *  - hints on momentary layers are late, so quick work stays dark.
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
#include <zmk/mic_mute.h>
#include <zmk/rgb_lighting.h>
#include <zmk/usb.h>
#include <zmk/workqueue.h>

#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/caps_word_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/hid_indicators_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/mic_mute_state_changed.h>
#include <zmk/events/scroll_lock_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
#include <zmk/events/split_layer_state_changed.h>
#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/central.h>
#endif

#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/hid_indicators.h>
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

/* HID indicator bits, as used by the upstream status code. */
#define ZMK_LED_NUMLOCK_BIT BIT(0)
#define ZMK_LED_CAPSLOCK_BIT BIT(1)
#define ZMK_LED_SCROLLLOCK_BIT BIT(2)

#define ANIM_INTERVAL_MS 50

/* How long a momentary layer has to be held with no key pressed before its
 * hints come up. */
#define HINT_DELAY_MS 500

static const struct device *const led_strip = DEVICE_DT_GET(STRIP_CHOSEN);

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
static const struct device *const ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

/* The layer/caps-word/endpoint events only exist in the central image (see the
 * guard around keymap.c in app/CMakeLists.txt); hints and the status picture
 * need keymap layer state, so they live there too. A peripheral gets the layer
 * state over the split link instead (CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE). */
#define LAYER_FEATURES (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
#define LAYER_STATE_AVAILABLE (LAYER_FEATURES || IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE))

static bool output_on;      /* strip is powered and being driven */
static bool render_pending; /* a render work item is queued */

#if LAYER_FEATURES
static bool caps_word_on;
#endif

#if !LAYER_FEATURES && IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
static uint32_t split_layer_state;
#endif

static bool layer_active(uint8_t layer) {
#if LAYER_FEATURES
    return zmk_keymap_layer_active(layer);
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
    return (split_layer_state & BIT(layer)) != 0;
#else
    ARG_UNUSED(layer);
    return false;
#endif
}

/* ---- hint gate ----
 * A momentary hint layer is dark until it has been held for HINT_DELAY_MS with
 * no key pressed; then the hints cut in hard and stay until the layer is
 * released, so navigating fast never flashes in peripheral vision. Layers that
 * are their own only indication (Gaming, a toggle, Mouse) are drawn at once and
 * never touch the gate.
 */
static bool gate; /* late hints and the status picture may be drawn right now */

enum hint_mode {
    HINT_MODE_LATE, /* wait for idle, then stay until release */
    HINT_MODE_NOW,  /* show whenever the layer is active */
};

struct hint_layer {
    uint8_t layer;
    enum hint_mode mode;
};

static const struct hint_layer hint_layers[] = {
    {.layer = 1, .mode = HINT_MODE_LATE}, /* Nav */
    {.layer = 2, .mode = HINT_MODE_LATE}, /* Symbol */
    {.layer = 3, .mode = HINT_MODE_LATE}, /* Function */
    {.layer = 5, .mode = HINT_MODE_NOW},  /* Gaming */
    {.layer = 6, .mode = HINT_MODE_NOW},  /* Mouse, switched by the pads */
    {.layer = 7, .mode = HINT_MODE_LATE}, /* Magic */
};

static enum hint_mode hint_mode_for(uint8_t layer) {
    for (int i = 0; i < ARRAY_SIZE(hint_layers); i++) {
        if (hint_layers[i].layer == layer) {
            return hint_layers[i].mode;
        }
    }
    return HINT_MODE_NOW;
}

/* Whether a momentary layer's lights should be showing right now: used by the
 * hint pass and by the lock lamps, so a lamp waits exactly as long as its
 * layer's hints do. */
static bool hints_showing(uint8_t layer) {
    return layer_active(layer) && (hint_mode_for(layer) == HINT_MODE_NOW || gate);
}

/* HID indicator state, as the host last reported it; on a peripheral this
 * arrives through the split link (CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS). */
static zmk_hid_indicators_t hid_leds;

/* Microphone mute latch: owned by the keyboard (see behavior_mic_mute.c), and
 * mirrored to the right half with the layer state. */
static bool mic_muted;

/* Scroll Lock latch: owned by the keyboard too (see behavior_scroll_lock.c),
 * because no Wayland compositor reports Scroll Lock as a host LED. */
static bool scroll_locked;

#if LAYER_FEATURES

/* Set when a late hint layer produces a keycode, which means the layer is being
 * used rather than merely held idle. Working from keycodes instead of key
 * presses is what keeps the layer's own key out of it: holding Nav or Function
 * emits nothing by itself, so it can never count as usage no matter how the
 * press event and the layer change happen to be ordered. Cleared on release. */
static bool key_used;

static bool status_layer_held(void) {
    if (STATUS_LAYER < 0 || STATUS_LAYER >= 32) {
        return false;
    }
    return layer_active((uint8_t)STATUS_LAYER);
}

static struct k_work_delayable gate_work;
static bool gate_work_pending;

static void request_render(void);

static void sync_split_state(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
    zmk_split_central_update_layer_state(zmk_keymap_layer_state(), gate, mic_muted,
                                         scroll_locked);
#endif
}

static bool any_late_hint_layer(void) {
    if (status_layer_held()) {
        return true;
    }
    for (int i = 0; i < ARRAY_SIZE(hint_layers); i++) {
        if (hint_layers[i].mode == HINT_MODE_LATE && layer_active(hint_layers[i].layer)) {
            return true;
        }
    }
    return false;
}

static void gate_cancel(void) {
    k_work_cancel_delayable(&gate_work);
    gate_work_pending = false;
}

static void gate_schedule(void) {
    if (!gate_work_pending) {
        gate_work_pending = true;
        k_work_reschedule(&gate_work, K_MSEC(HINT_DELAY_MS));
    }
}

static void gate_open(void) {
    gate = true;
    sync_split_state();
    request_render();
}

static void gate_close(void) {
    gate_cancel();
    if (gate) {
        gate = false;
        sync_split_state();
        request_render();
    }
}

static void gate_cb(struct k_work *work) {
    gate_work_pending = false;
    if (any_late_hint_layer() && !key_used) {
        gate_open();
    }
}

static K_WORK_DELAYABLE_DEFINE(gate_work, gate_cb);

/* Called on a layer change, and when something was actually typed. */
static void gate_evaluate(bool used) {
    if (!any_late_hint_layer()) {
        key_used = false;
        gate_close();
        return;
    }

    if (gate) {
        return; /* already showing: stays until the layer is released */
    }

    if (used) {
        key_used = true;
    }

    if (key_used) {
        gate_cancel();
        return;
    }

    gate_schedule();
}

#endif /* LAYER_FEATURES */

static void request_render(void);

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

/* ---- state lights ----
 * Never gated: these say what is on, not what a key would do. Drawn before the
 * hints, so a hint that shares a pixel wins while its layer is showing.
 */

#define STATE_LEVEL (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / 2)
#define DIM_LEVEL (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / 4)
#define BRT_LEVEL CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX

/* Locks are red, matching the pixels the Magic layer already uses for them. */
#define CAPS_WORD_COLOR {.r = DIM_LEVEL, .g = 0, .b = 0} /* dim: Caps Word */
#define LOCK_OFF_COLOR {.r = STATE_LEVEL / 8, .g = STATE_LEVEL / 8, .b = STATE_LEVEL / 8}
#define CAPS_LOCK_COLOR {.r = BRT_LEVEL, .g = 0, .b = 0} /* full: a real Caps Lock */
#define NUMLOCK_COLOR {.r = STATE_LEVEL, .g = 0, .b = 0} /* half: NumLock */

/* Caps Word is shown on the left thumb (LH T2); a latched Caps Lock adds the
 * key that turns it off (RH C6R4) so it can be found under the right hand. */
#define CAPS_PIXEL_LH 1  /* LH T2 */
#define CAPS_PIXEL_RH 29 /* RH C6R4, the Caps Word key */

static bool caps_lock_on(void) { return (hid_leds & ZMK_LED_CAPSLOCK_BIT) != 0; }

#if DT_NODE_HAS_COMPAT(DT_ROOT, go60_rh)
/* The lamps sit on the layers that hold their key: NumLock on Nav's "7", Scroll
 * Lock on Magic's "7". Both go through hints_showing(), so a lamp waits for
 * the same idle delay its layer's hints do. */
#define NUMLOCK_PIXEL 7   /* RH C2R1, the "7" key on Nav */
#define SCROLLLOCK_PIXEL 7 /* RH C2R1, the "7" key on Magic */

static bool numlock_on(void) { return (hid_leds & ZMK_LED_NUMLOCK_BIT) != 0; }
static bool scrolllock_on(void) { return scroll_locked; }
#endif

static bool state_wanted(void) {
    if (caps_lock_on()) {
        return true;
    }
#if LAYER_FEATURES
    if (caps_word_on) {
        return true;
    }
#endif
#if DT_NODE_HAS_COMPAT(DT_ROOT, go60_rh)
    return (numlock_on() && hints_showing(1)) || (scrolllock_on() && hints_showing(7));
#else
    return false;
#endif
}

/* Red across both top rows while the microphone is muted: at full brightness
 * when the keyboard is on USB, dim on battery. Drawn under the state lights and
 * the hints, so a momentary layer overrides it.
 * LH row 1: 26 22 17 12 7 3, RH row 1: 3 7 12 17 22 26 - the same numbers. */
static const uint8_t bar_pixels[] = {3, 7, 12, 17, 22, 26};

static bool usb_powered(void);

static void compose_bar(struct led_rgb *frame) {
    if (!mic_muted) {
        return;
    }

    uint8_t level = usb_powered() ? CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX
                                  : CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / 4;
    struct led_rgb red = {.r = level, .g = 0, .b = 0};

    for (int i = 0; i < ARRAY_SIZE(bar_pixels); i++) {
        frame[bar_pixels[i]] = red;
    }
}

static void compose_state(struct led_rgb *frame) {
    /* A latched Caps Lock wins the pixel: it is the state that changes what
     * typing does, while Caps Word is only a convenience. */
    if (caps_lock_on()) {
#if LAYER_FEATURES
        frame[CAPS_PIXEL_LH] = (struct led_rgb)CAPS_LOCK_COLOR;
#endif
#if DT_NODE_HAS_COMPAT(DT_ROOT, go60_rh)
        frame[CAPS_PIXEL_RH] = (struct led_rgb)CAPS_LOCK_COLOR;
#endif
    } else {
#if LAYER_FEATURES
        if (caps_word_on) {
            frame[CAPS_PIXEL_LH] = (struct led_rgb)CAPS_WORD_COLOR;
        }
#endif
    }

#if DT_NODE_HAS_COMPAT(DT_ROOT, go60_rh)
    /* A lock shows as a lamp with two faces on the layer that holds its key:
     * red while the lock is on, a faint grey while it is off, so the key still
     * reads as a key. */
    if (hints_showing(1)) {
        frame[NUMLOCK_PIXEL] = numlock_on() ? (struct led_rgb)NUMLOCK_COLOR
                                            : (struct led_rgb)LOCK_OFF_COLOR;
    }
    if (hints_showing(7)) {
        frame[SCROLLLOCK_PIXEL] = scrolllock_on() ? (struct led_rgb)NUMLOCK_COLOR
                                                  : (struct led_rgb)LOCK_OFF_COLOR;
    }
#endif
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
#define HALF (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX / 2)

/* HINT_AT takes a web colour and scales it to the given level, so every hint
 * follows the brightness setting. Momentary layers (Nav, Function and the
 * status picture) are drawn at half brightness because they only appear while
 * the hand is on that layer; always-on hints such as Gaming stay at DIM.
 *
 * LEVEL is a fraction of BRT_MAX, the configured brightness ceiling, so the
 * divisor is BRT_MAX and not 255: dividing by 255 dimmed every hint to about a
 * sixth of its value, leaving only the pure reds visible. */
#define HINT_AT(LEVEL, R, G, B)                                                                    \
    {.r = ((LEVEL) * (R)) / BRT, .g = ((LEVEL) * (G)) / BRT, .b = ((LEVEL) * (B)) / BRT}

#define C_SKY HINT_AT(HALF, 0x22, 0xD3, 0xEE)    /* cyan */
#define C_AMBER HINT_AT(HALF, 0xFB, 0xBF, 0x24)  /* amber */
#define C_VIOLET HINT_AT(HALF, 0xC0, 0x84, 0xFC) /* violet */
#define C_TEAL HINT_AT(HALF, 0x14, 0xB8, 0xA6)   /* operator teal */
#define C_SLATE HINT_AT(HALF, 0x64, 0x74, 0x8B)  /* Tab */
#define C_INDIGO HINT_AT(HALF, 0x63, 0x66, 0xF1) /* Enter */
#define C_GREEN HINT_AT(HALF, 0x34, 0xD3, 0x99)  /* F13-F16 */
#define C_ORANGE HINT_AT(HALF, 0xFB, 0x92, 0x3C) /* F17-F20 */
#define C_BLUE HINT_AT(HALF, 0x60, 0xA5, 0xFA)   /* F21-F24 */
#define C_ANGLE HINT_AT(HALF, 0x81, 0x8C, 0xF8) /* angle brackets */
#define C_OPER HINT_AT(HALF, 0xF4, 0x72, 0xB6)   /* operators */
#define C_BASE HINT_AT(HALF, 0x94, 0xA3, 0xB8)   /* AltGr letters, the base colour */
#define C_CAPTURE HINT_AT(HALF, 0xA3, 0xE6, 0x35) /* screen recorder bindings */
#define C_BLANK HINT_AT(DIM, 0x94, 0xA3, 0xB8)   /* an F key with nothing bound to it */
#define C_PAD HINT_AT(HALF, 0xCB, 0xD5, 0xE1)    /* Mouse: the pad is live, slate white */

/* The one always-on hint layer stays at DIM. */
#define C_SKY_DIM HINT_AT(DIM, 0x22, 0xD3, 0xEE)

/*
 * Go60 LH LED pixel indices          Go60 RH LED pixel indices
 *   26 22 17 12  7  3                 3  7 12 17 22 26
 *   27 23 18 13  8  4                 4  8 13 18 23 27
 *   28 24 19 14  9  5                 5  9 14 19 24 28
 *   29 25 20 15 10  6                 6 10 15 20 25 29
 *         21 16 11   0 1 2                  11 16 21   2 1 0
 *
 * The numbering runs from the outside in on both halves; each half has its own
 * tables because a layer puts different keys on each side.
 */

#if DT_NODE_HAS_COMPAT(DT_ROOT, go60_rh)

/* Nav: digits and every 0 amber, operators teal, decimal its own, Tab and
 * Enter keep their own hue. */
static const struct key_indicator nav_indicators[] = {
    {.pixel = 4, .color = C_TEAL},   /* KP_MULTIPLY (C1R2) */
    {.pixel = 8, .color = C_AMBER},  /* KP_N7 (C2R2) */
    {.pixel = 13, .color = C_AMBER}, /* KP_N8 (C3R2) */
    {.pixel = 18, .color = C_AMBER}, /* KP_N9 (C4R2) */
    {.pixel = 23, .color = C_TEAL},  /* KP_MINUS (C5R2) */
    {.pixel = 5, .color = C_TEAL},   /* KP_DIVIDE (C1R3) */
    {.pixel = 9, .color = C_AMBER},  /* KP_N4 (C2R3) */
    {.pixel = 14, .color = C_AMBER}, /* KP_N5 (C3R3) */
    {.pixel = 19, .color = C_AMBER}, /* KP_N6 (C4R3) */
    {.pixel = 24, .color = C_TEAL},  /* KP_PLUS (C5R3) */
    {.pixel = 6, .color = C_SLATE},  /* TAB (C1R4) */
    {.pixel = 10, .color = C_AMBER}, /* KP_N1 (C2R4) */
    {.pixel = 15, .color = C_AMBER}, /* KP_N2 (C3R4) */
    {.pixel = 20, .color = C_AMBER}, /* KP_N3 (C4R4) */
    {.pixel = 25, .color = C_INDIGO},/* KP_ENTER (C5R4) */
    {.pixel = 11, .color = C_AMBER}, /* KP_N0 */
    {.pixel = 16, .color = C_AMBER}, /* KP_00 */
    {.pixel = 21, .color = C_SKY},   /* KP_DOT */
};

/* Function: F6-F10 on the number row, F11 on O and F12 on P, in groups of four
 * from F1 on the left half. */
static const struct key_indicator function_indicators[] = {
    {.pixel = 3, .color = C_AMBER},  /* F6  (C1R1) */
    {.pixel = 7, .color = C_AMBER},  /* F7  (C2R1) */
    {.pixel = 12, .color = C_AMBER}, /* F8  (C3R1) */
    {.pixel = 17, .color = C_VIOLET},/* F9  (C4R1) */
    {.pixel = 22, .color = C_VIOLET},/* F10 (C5R1) */
    {.pixel = 18, .color = C_VIOLET},/* F11 (C4R2, O) */
    {.pixel = 23, .color = C_VIOLET},/* F12 (C5R2, P) */
    {.pixel = 4, .color = C_TEAL},   /* Y (C1R2): select the Clean layer */
    {.pixel = 8, .color = C_TEAL},   /* U (C2R2): select the Gaming layer */
};

/* Mouse: the layer the pads switch in while a gesture runs. Only the right
 * inner thumb is lit: that is the left click the pad sends, and nothing else on
 * the layer is a physical key. */
static const struct key_indicator mouse_indicators[] = {
    {.pixel = 2, .color = C_PAD}, /* RH T3, the inner thumb, &mkp LCLK */
};

/* Symbol: seven families, the same on both halves. Brackets and braces cyan,
 * angle brackets indigo, quotes amber, slashes green, operators pink, the
 * shifted-digit symbols orange, and the AltGr letters in a blue-grey base. */
static const struct key_indicator symbol_indicators[] = {
    {.pixel = 3, .color = C_BASE},    /* AltGr-backslash (C1R1) */
    {.pixel = 7, .color = C_BASE},    /* AltGr-minus     (C2R1) */
    {.pixel = 12, .color = C_BASE},   /* AltGr-bracket   (C3R1) */
    {.pixel = 17, .color = C_BASE},   /* AltGr-zero      (C4R1) */
    {.pixel = 4, .color = C_AMBER},   /* quote           (C1R2) */
    {.pixel = 8, .color = C_BASE},    /* AltGr-u         (C2R2) */
    {.pixel = 13, .color = C_BASE},   /* AltGr-i         (C3R2) */
    {.pixel = 18, .color = C_BASE},   /* AltGr-o         (C4R2) */
    {.pixel = 23, .color = C_BASE},   /* AltGr-4         (C5R2) */
    {.pixel = 27, .color = C_BASE},   /* AltGr-d         (C6R2) */
    {.pixel = 5, .color = C_AMBER},   /* double quote    (C1R3) */
    {.pixel = 9, .color = C_SKY},     /* (               (C2R3) */
    {.pixel = 14, .color = C_SKY},    /* )               (C3R3) */
    {.pixel = 19, .color = C_ORANGE}, /* hash            (C4R3) */
    {.pixel = 24, .color = C_BASE},   /* AltGr-e         (C5R3) */
    {.pixel = 28, .color = C_BASE},   /* AltGr-a         (C6R3) */
    {.pixel = 6, .color = C_ORANGE},  /* ampersand       (C1R4) */
    {.pixel = 10, .color = C_OPER},   /* plus            (C2R4) */
    {.pixel = 15, .color = C_ORANGE}, /* percent         (C3R4) */
    {.pixel = 20, .color = C_BASE},   /* AltGr-dot       (C4R4) */
    {.pixel = 25, .color = C_BASE},   /* AltGr-t         (C5R4) */
    {.pixel = 29, .color = C_BASE},   /* AltGr-m         (C6R4) */
};

/* Gaming: an arrow cluster where the right hand rests, in blue. */
static const struct key_indicator gaming_indicators[] = {
    {.pixel = 11, .color = C_BLUE}, /* LEFT  (C2R5) */
    {.pixel = 16, .color = C_BLUE}, /* DOWN  (C3R5) */
    {.pixel = 21, .color = C_BLUE}, /* RIGHT (C4R5) */
    {.pixel = 15, .color = C_BLUE}, /* UP    (C3R4, the comma key) */
};

/* Magic: the rare keys where a full-size keyboard has them. Dim slate, the same
 * grey as an unbound F key. Scroll Lock is not here: it has a state, so it is
 * drawn as a lamp in compose_state(). */
static const struct key_indicator utility_indicators[] = {
    {.pixel = 3, .color = C_BLANK},  /* 6: Print Screen */
    {.pixel = 12, .color = C_BLANK}, /* 8: Pause/Break */
    {.pixel = 4, .color = C_BLANK},  /* Y: Insert */
    {.pixel = 21, .color = C_BLANK}, /* the key by the right arrow: Menu */
};

static const struct layer_indicator_set layer_indicator_sets[] = {
    {.layer = 1, .indicators = nav_indicators, .count = ARRAY_SIZE(nav_indicators)},
    {.layer = 2, .indicators = symbol_indicators, .count = ARRAY_SIZE(symbol_indicators)},
    {.layer = 3, .indicators = function_indicators, .count = ARRAY_SIZE(function_indicators)},
    {.layer = 5, .indicators = gaming_indicators, .count = ARRAY_SIZE(gaming_indicators)},
    {.layer = 6, .indicators = mouse_indicators, .count = ARRAY_SIZE(mouse_indicators)},
    {.layer = 7, .indicators = utility_indicators, .count = ARRAY_SIZE(utility_indicators)},
};

#else /* left half */

/* Nav: arrows amber, Home/End violet, the two hold keys that give PgUp and
 * PgDn teal. */
static const struct key_indicator nav_indicators[] = {
    {.pixel = 13, .color = C_AMBER}, /* ↑ UP (C3R2) */
    {.pixel = 18, .color = C_AMBER}, /* Ctrl+← (C4R2) */
    {.pixel = 8, .color = C_AMBER},  /* Ctrl+→ (C2R2) */
    {.pixel = 19, .color = C_AMBER}, /* ← LEFT (C4R3) */
    {.pixel = 14, .color = C_AMBER}, /* ↓ DOWN (C3R3) */
    {.pixel = 9, .color = C_AMBER},  /* → RIGHT (C2R3) */
    {.pixel = 24, .color = C_VIOLET},/* Home (C5R3) */
    {.pixel = 5, .color = C_VIOLET}, /* End (C1R3) */
    {.pixel = 4, .color = C_TEAL},   /* PgUp (C1R2, hold) */
    {.pixel = 6, .color = C_TEAL},   /* PgDn (C1R4, hold) */
};

/* Clean: the ESDF cluster on its own, which is also how you can tell the layer
 * is on at all, since the layout is otherwise a base lookalike. */
static const struct key_indicator clean_indicators[] = {
    {.pixel = 13, .color = C_SKY_DIM}, /* E */
    {.pixel = 19, .color = C_SKY_DIM}, /* S */
    {.pixel = 14, .color = C_SKY_DIM}, /* D */
    {.pixel = 9, .color = C_SKY_DIM},  /* F */
};

/* Gaming: the ESDF cluster in cyan, plus the seam of each shifted row. The rows
 * wrap around, so both ends are marked: the outer ends (Q, A, Z) amber and the
 * inner ends (T, G, B) violet. */
static const struct key_indicator gaming_indicators[] = {
    {.pixel = 13, .color = C_SKY_DIM}, /* E, sends W */
    {.pixel = 19, .color = C_SKY_DIM}, /* S, sends A */
    {.pixel = 14, .color = C_SKY_DIM}, /* D, sends S */
    {.pixel = 9, .color = C_SKY_DIM},  /* F, sends D */
    {.pixel = 23, .color = C_AMBER},   /* Q, outer end of the first row */
    {.pixel = 24, .color = C_AMBER},   /* A, outer end of the second row */
    {.pixel = 25, .color = C_AMBER},   /* Z, outer end of the third row */
    {.pixel = 4, .color = C_VIOLET},   /* T, inner end of the first row */
    {.pixel = 5, .color = C_VIOLET},   /* G, inner end of the second row */
    {.pixel = 6, .color = C_VIOLET},   /* B, inner end of the third row */
};

/* Function: F1-F12 in groups of four from the left, F13-F24 on the letter rows
 * in three rows of four. */
static const struct key_indicator function_indicators[] = {
    {.pixel = 22, .color = C_SKY},    /* F1  (C5R1) */
    {.pixel = 17, .color = C_SKY},    /* F2  (C4R1) */
    {.pixel = 12, .color = C_SKY},    /* F3  (C3R1) */
    {.pixel = 7, .color = C_SKY},     /* F4  (C2R1) */
    {.pixel = 3, .color = C_AMBER},   /* F5  (C1R1) */
    {.pixel = 23, .color = C_BLANK},   /* F13 (C5R2), unbound */
    {.pixel = 18, .color = C_BLANK},   /* F14 (C4R2), unbound */
    {.pixel = 13, .color = C_BLANK},   /* F15 (C3R2), unbound */
    {.pixel = 8, .color = C_CAPTURE},  /* F16 (C2R2), save the last three minutes */
    {.pixel = 24, .color = C_BLANK},   /* F17 (C5R3), unbound */
    {.pixel = 19, .color = C_BLANK},   /* F18 (C4R3), unbound */
    {.pixel = 14, .color = C_BLANK},   /* F19 (C3R3), unbound */
    {.pixel = 9, .color = C_BLANK},    /* F20 (C2R3), unbound */
    {.pixel = 25, .color = C_CAPTURE}, /* F21 (C5R4), toggle the recorder overlay */
    {.pixel = 20, .color = C_BLANK},   /* F22 (C4R4), unbound */
    /* F23 and F24 are not on this layer: the thumbs send them. */
};

static const struct key_indicator symbol_indicators[] = {
    {.pixel = 22, .color = C_GREEN},  /* slash           (C5R1) */
    {.pixel = 17, .color = C_SKY},    /* (               (C4R1) */
    {.pixel = 12, .color = C_SKY},    /* )               (C3R1) */
    {.pixel = 7, .color = C_GREEN},   /* backslash       (C2R1) */
    {.pixel = 3, .color = C_AMBER},   /* triple backtick (C1R1) */
    {.pixel = 27, .color = C_AMBER},  /* backtick        (C6R2) */
    {.pixel = 23, .color = C_SKY},    /* [               (C5R2) */
    {.pixel = 18, .color = C_SKY},    /* {               (C4R2) */
    {.pixel = 13, .color = C_SKY},    /* }               (C3R2) */
    {.pixel = 8, .color = C_SKY},     /* ]               (C2R2) */
    {.pixel = 4, .color = C_ORANGE},  /* !               (C1R2) */
    {.pixel = 24, .color = C_ORANGE}, /* ^               (C5R3) */
    {.pixel = 19, .color = C_OPER},   /* =               (C4R3) */
    {.pixel = 14, .color = C_OPER},   /* -               (C3R3) */
    {.pixel = 9, .color = C_ORANGE},  /* $               (C2R3) */
    {.pixel = 5, .color = C_GREEN},   /* ?               (C1R3) */
    {.pixel = 29, .color = C_OPER},   /* ~               (C6R4) */
    {.pixel = 25, .color = C_ANGLE},  /* <               (C5R4) */
    {.pixel = 20, .color = C_GREEN},  /* |               (C4R4) */
    {.pixel = 15, .color = C_OPER},   /* _               (C3R4) */
    {.pixel = 10, .color = C_ANGLE},  /* >               (C2R4) */
    {.pixel = 6, .color = C_OPER},    /* *               (C1R4) */
    {.pixel = 0, .color = C_ORANGE},  /* :               (T1) */
    {.pixel = 2, .color = C_ORANGE},  /* @               (T3) */
};

static const struct layer_indicator_set layer_indicator_sets[] = {
    {.layer = 1, .indicators = nav_indicators, .count = ARRAY_SIZE(nav_indicators)},
    {.layer = 2, .indicators = symbol_indicators, .count = ARRAY_SIZE(symbol_indicators)},
    {.layer = 3, .indicators = function_indicators, .count = ARRAY_SIZE(function_indicators)},
    {.layer = 4, .indicators = clean_indicators, .count = ARRAY_SIZE(clean_indicators)},
    {.layer = 5, .indicators = gaming_indicators, .count = ARRAY_SIZE(gaming_indicators)},
};

#endif /* half */

static bool hints_wanted(void) {
    for (int s = 0; s < ARRAY_SIZE(layer_indicator_sets); s++) {
        const uint8_t layer = layer_indicator_sets[s].layer;
        if (layer_active(layer) && (hint_mode_for(layer) == HINT_MODE_NOW || gate)) {
            return true;
        }
    }
    return false;
}

static void compose_hints(struct led_rgb *frame) {
    for (int s = 0; s < ARRAY_SIZE(layer_indicator_sets); s++) {
        const uint8_t layer = layer_indicator_sets[s].layer;
        if (!layer_active(layer) || (hint_mode_for(layer) == HINT_MODE_LATE && !gate)) {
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

static bool status_wanted(void) { return gate && status_layer_held(); }

#else /* !HAS_INDICATORS */

static size_t build_status(struct led_rgb *frame) {
    ARG_UNUSED(frame);
    return 0;
}
static bool status_wanted(void) { return false; }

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
    return zmk_rgb_underglow_is_on() || hints_wanted() || state_wanted() || status_wanted() ||
           mic_muted;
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

    compose_state(frame);
    compose_bar(frame);
    compose_hints(frame);

    if (status_wanted()) {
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
#if LAYER_FEATURES
    if (as_zmk_mic_mute_state_changed(eh)) {
        mic_muted = as_zmk_mic_mute_state_changed(eh)->muted;
        sync_split_state();
    }

    if (as_zmk_scroll_lock_state_changed(eh)) {
        scroll_locked = as_zmk_scroll_lock_state_changed(eh)->locked;
        sync_split_state();
    }
#endif

    const struct zmk_hid_indicators_changed *leds = as_zmk_hid_indicators_changed(eh);
    if (leds) {
        hid_leds = leds->indicators;
    }

#if LAYER_FEATURES
    if (as_zmk_caps_word_state_changed(eh)) {
        caps_word_on = as_zmk_caps_word_state_changed(eh)->state;
    }

    if (as_zmk_layer_state_changed(eh)) {
        gate_evaluate(false);
        /* The mask itself changed, so the peripheral needs it whether or not the
         * gate moved; otherwise always-on layers never light over there. */
        sync_split_state();
    }

    const struct zmk_activity_state_changed *activity = as_zmk_activity_state_changed(eh);
    if (activity && activity->state == ZMK_ACTIVITY_ACTIVE) {
        /* A peripheral that slept has stale state; resend the whole picture. */
        sync_split_state();
    }
#else
#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
    const struct zmk_split_layer_state_changed *split = as_zmk_split_layer_state_changed(eh);
    if (split) {
        split_layer_state = split->layer_state;
        mic_muted = split->mic_muted;
        scroll_locked = split->scroll_locked;
        bool was = gate;
        gate = split->hints_gate;
        if (was != gate) {
            request_render();
        }
    }
#endif
#endif
    request_render();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_lighting, lighting_event_listener);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_hid_indicators_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_activity_state_changed);
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
ZMK_SUBSCRIPTION(rgb_lighting, zmk_usb_conn_state_changed);
#endif
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
ZMK_SUBSCRIPTION(rgb_lighting, zmk_battery_state_changed);
#endif
#if LAYER_FEATURES
ZMK_SUBSCRIPTION(rgb_lighting, zmk_mic_mute_state_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_scroll_lock_state_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_caps_word_state_changed);
ZMK_SUBSCRIPTION(rgb_lighting, zmk_endpoint_changed);
#else
#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_LAYER_STATE)
ZMK_SUBSCRIPTION(rgb_lighting, zmk_split_layer_state_changed);
#endif
#endif

#if LAYER_FEATURES

/* Something was typed: the layer is in use, so its hints stay dark. */
static int lighting_key_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev && ev->state) {
        gate_evaluate(true);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_lighting_keys, lighting_key_listener);
ZMK_SUBSCRIPTION(rgb_lighting_keys, zmk_keycode_state_changed);

#endif /* LAYER_FEATURES */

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
#if LAYER_FEATURES
    hid_leds = zmk_hid_indicators_get_current_profile();
#endif

    request_render();
    return 0;
}

SYS_INIT(zmk_rgb_lighting_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
