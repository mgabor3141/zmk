/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>

/*
 * Scroll Lock latch. The keyboard owns this state: a press toggles it and sends
 * the Scroll Lock usage to the host, so the lamp follows the latch instead of a
 * host LED bit that Wayland compositors never report.
 */
bool zmk_scroll_lock_is_locked(void);

/* Sets the latch and raises zmk_scroll_lock_state_changed when it actually changes. */
int zmk_scroll_lock_set(bool locked);
