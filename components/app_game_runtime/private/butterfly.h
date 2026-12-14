// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One large procedural butterfly hovering in the dark, rendered natively at
 * full panel resolution. Three looks: iridescent glass, blue X-ray scan with
 * a tracking HUD, and a glitching hologram. Black stays black for the prism. */
#define BF_RES 480

typedef struct butterfly butterfly_t;

typedef struct {
    uint32_t tick;
    uint8_t skin;      /* 0 glass, 1 x-ray, 2 hologram */
    bool touch;
    bool swarm;        /* wings dissolved into particles */
    uint16_t particles;
} butterfly_stats_t;

butterfly_t *butterfly_create(uint32_t seed);
void butterfly_destroy(butterfly_t *bf);
void butterfly_update(butterfly_t *bf);
void butterfly_render(butterfly_t *bf);
/* fb must hold BF_RES rows of at least BF_RES pixels. */
void butterfly_blit(const butterfly_t *bf, uint16_t *fb, size_t stride_pixels);

/* Screen coordinates are fractions (0..1) of the logical (unflipped) view.
 * Dragging turns the butterfly; after butterfly_long_press() the wings
 * dissolve into a swarm that follows the finger until it lifts. */
void butterfly_set_touch(butterfly_t *bf, bool active, float sx, float sy);
void butterfly_long_press(butterfly_t *bf);
void butterfly_next_skin(butterfly_t *bf);
butterfly_stats_t butterfly_stats(const butterfly_t *bf);
