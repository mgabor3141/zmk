/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/keymap.h>
#include <zmk/gaming_layers.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Which of the two layers the toggle should return to; not persisted, so a
 * fresh boot starts on the real gaming layer. */
static uint8_t last_gaming = ZMK_GAMING_LAYER_GAMING;

static bool active(uint8_t layer) { return zmk_keymap_layer_active(layer); }

static void leave(void) {
    if (active(ZMK_GAMING_LAYER_CLEAN)) {
        zmk_keymap_layer_deactivate(ZMK_GAMING_LAYER_CLEAN, false);
    }
    if (active(ZMK_GAMING_LAYER_GAMING)) {
        zmk_keymap_layer_deactivate(ZMK_GAMING_LAYER_GAMING, false);
    }
}

static void enter(uint8_t layer) {
    leave();
    last_gaming = layer;
    LOG_DBG("gaming layer %d", layer);
    zmk_keymap_layer_activate(layer, false);
}

bool zmk_gaming_layers_active(void) {
    return active(ZMK_GAMING_LAYER_CLEAN) || active(ZMK_GAMING_LAYER_GAMING);
}

void zmk_gaming_layers_switch(uint8_t layer) {
    if (layer == 0) {
        if (zmk_gaming_layers_active()) {
            leave();
            return;
        }
        enter(last_gaming);
        return;
    }

    enter(layer);
}
