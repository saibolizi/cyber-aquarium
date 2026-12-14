// SPDX-License-Identifier: Apache-2.0
#pragma once

#define GAME_NAME "pixel_fireworks"
/* Viewport dimensions in pixels; fixed update frequency in Hz. */
enum { GAME_WIDTH = 480, GAME_HEIGHT = 480, GAME_TICK_HZ = 30 };
/* Action 5 stands in for the physical AI key in the Host simulator. */
enum { GAME_ACTION_PAUSE = 3, GAME_ACTION_RESET = 4, GAME_ACTION_AI_KEY = 5 };

/* Physical AI key (GPIO7, active low). It sits at the upper right of the
 * upright screen; food drops into the water straight above that x position
 * (clamped to the skylight opening). */
#define AI_KEY_GPIO 7
#define AI_KEY_SCREEN_X 372

/* Gesture timing in logic ticks (30 Hz). */
enum {
    CLICK_MAX_TICKS = 15,     /* longer presses are not clicks */
    DOUBLE_CLICK_TICKS = 11,  /* second click must land within ~0.37 s */
    LONG_PRESS_TICKS = 27,    /* ~0.9 s hold flips front/back view */
    LONG_PRESS_SLOP = 14,     /* px a long press may drift */
    EDGE_ZONE = 48,           /* swipes that start this close to a side edge */
    EDGE_SWIPE_MIN = 90,      /* ... and travel this far switch scenes */
    FADE_TICKS = 6,
    TAP_FLASH_TICKS = 12,     /* ~0.4 s confirmation ring after a prism double tap */
    DOTS_TICKS = 70,
};
