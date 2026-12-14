// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Skylight aquarium scene, rendered natively at full panel resolution into
 * its own RGB buffer; aquarium_blit() converts it to RGB565 with fine dither. */
#define AQ_RES 480

typedef struct aquarium aquarium_t;

typedef struct {
    uint32_t tick;
    uint16_t fish;
    uint16_t food;
    uint16_t ripples;
    bool back_view;
    bool touch;
} aquarium_stats_t;

aquarium_t *aquarium_create(uint32_t seed);
void aquarium_destroy(aquarium_t *aq);
void aquarium_update(aquarium_t *aq);
void aquarium_render(aquarium_t *aq);
/* fb must hold AQ_RES rows of at least AQ_RES pixels. */
void aquarium_blit(const aquarium_t *aq, uint16_t *fb, size_t stride_pixels);

/* Screen coordinates are fractions (0..1) of the logical (unflipped) view. */
void aquarium_set_touch(aquarium_t *aq, bool active, float sx, float sy);
void aquarium_drop_food(aquarium_t *aq, float sx);
void aquarium_toggle_view(aquarium_t *aq);
aquarium_stats_t aquarium_stats(const aquarium_t *aq);
