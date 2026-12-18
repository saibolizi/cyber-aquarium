// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Two goldfish swimming over ice cubes in pale blue water, with rising
 * bubbles. Background and fish are GPT-generated pictures. */
#define IF_RES 480

typedef struct icefish icefish_t;

typedef struct {
    uint32_t tick;
    bool touch;
    uint16_t bubbles;
} icefish_stats_t;

icefish_t *icefish_create(uint32_t seed);
void icefish_destroy(icefish_t *s);
void icefish_update(icefish_t *s);
void icefish_render(icefish_t *s);
/* fb must hold IF_RES rows of at least IF_RES pixels. */
void icefish_blit(const icefish_t *s, uint16_t *fb, size_t stride_pixels);

/* Screen coordinates are fractions (0..1) of the logical view. While touched
 * the fish swim toward the finger. A click makes both fish dart and sends up
 * a burst of bubbles. */
void icefish_set_touch(icefish_t *s, bool active, float sx, float sy);
void icefish_click(icefish_t *s, float sx);
icefish_stats_t icefish_stats(const icefish_t *s);
