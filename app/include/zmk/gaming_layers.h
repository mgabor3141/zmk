/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Layer ids of the two alternative base layers. */
#define ZMK_GAMING_LAYER_CLEAN 4
#define ZMK_GAMING_LAYER_GAMING 5

bool zmk_gaming_layers_active(void);

/*
 * switch(0) toggles: leave both layers if one is on, otherwise enter the one
 * used last. switch(N) selects layer N and remembers it for next time.
 */
void zmk_gaming_layers_switch(uint8_t layer);
