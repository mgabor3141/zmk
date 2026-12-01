/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>

/*
 * RGB lighting layer: per-key layer hints, the held status picture and the
 * strip power policy. Kept out of rgb_underglow.c so the upstream effect code
 * stays intact apart from a handful of port calls.
 */

/* Called by the underglow control surface (RGB keys, settings load, init). */
void zmk_rgb_lighting_update(void);

/* Port: implemented by rgb_underglow.c for this module. */
struct led_rgb;
struct led_rgb *zmk_rgb_underglow_frame(void);
void zmk_rgb_underglow_advance_effect(void);
bool zmk_rgb_underglow_is_on(void);
bool zmk_rgb_underglow_effect_animated(void);
