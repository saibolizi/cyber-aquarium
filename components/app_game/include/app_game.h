// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque fireworks model owned by one loop; no concurrent or ISR access.
 * The model simulates particles on a square LED-dot grid and exposes the
 * resulting light field; it never draws or touches hardware. */
typedef struct app_game *app_game_handle_t;

typedef enum {
    APP_GAME_OK = 0,
    APP_GAME_INVALID_ARGUMENT,
    APP_GAME_NO_MEMORY,
} app_game_err_t;

/** LED dots per side of the square grid. */
enum { APP_GAME_GRID = 40 };

typedef struct {
    uint16_t width;    /**< Viewport width in pixels, 1..65535. */
    uint16_t height;   /**< Viewport height in pixels, 1..65535. */
    uint32_t seed;     /**< Random seed; 0 selects a fixed default. */
} app_game_config_t;

/** Linear light of one dot; 1.0 is full color, larger values bloom to white. */
typedef struct {
    float r;
    float g;
    float b;
} app_game_light_t;

typedef struct {
    uint32_t tick;       /**< Update count, wraps modulo 2^32; not milliseconds. */
    int32_t pointer_x;   /**< Pixels from left edge, 0..width-1. */
    int32_t pointer_y;   /**< Pixels from top edge, 0..height-1. */
    bool pointer_down;
    bool paused;
    uint16_t particles;  /**< Live particles (rockets and sparks). */
    uint32_t launches;   /**< Rockets launched since reset. */
} app_game_snapshot_t;

/** Copy config and create a caller-owned model; arguments must be non-NULL.
 * Width/height must be positive; clears *out_handle on failure. */
app_game_err_t app_game_create(const app_game_config_t *config, app_game_handle_t *out_handle);

/** Free the model and clear the handle. NULL pointer/handle is a no-op. */
void app_game_destroy(app_game_handle_t *handle);

/** Clear particles, light, input, tick and pause state; keep viewport and seed. */
void app_game_reset(app_game_handle_t handle);
/** Change pause state. NULL is a no-op. */
void app_game_set_paused(app_game_handle_t handle, bool paused);
/** Set pointer position in pixels and button state. A new press launches a
 * rocket that bursts at the pressed position. NULL handle is a no-op. */
void app_game_set_pointer(app_game_handle_t handle, int32_t x, int32_t y, bool pressed);
/** Advance one fixed tick unless paused. NULL handle is a no-op. */
void app_game_update(app_game_handle_t handle);
/** Return a value snapshot; NULL returns all zeros. */
app_game_snapshot_t app_game_read(app_game_handle_t handle);
/** Borrow the APP_GAME_GRID x APP_GAME_GRID light field, row-major from the
 * top-left. Valid until the next update/reset/destroy; NULL for NULL handle. */
const app_game_light_t *app_game_light(app_game_handle_t handle);

#ifdef __cplusplus
}
#endif
