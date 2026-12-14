// SPDX-License-Identifier: Apache-2.0
#pragma once
/* Prism double-tap detector. Tapping the glass prism jolts the board, which
 * the on-board accelerometer sees as a short spike; two short spikes close
 * together are a double tap. Thresholds come from measurements on the device
 * (still noise ~0.002 g, light taps 0.05-0.10 g, firm taps 0.15-0.32 g, taps
 * of one double 160-220 ms apart, ringing 60-80 ms after a tap).
 * Single owner: the game module state; feed and draw from the game thread. */
#include <stdbool.h>
#include <stdint.h>

/* Set to 1 to show the live measurement overlay used for tuning. */
#ifndef TAP_PROBE_OVERLAY
#define TAP_PROBE_OVERLAY 0
#endif

enum {
    TAP_PROBE_HISTORY = 160,   /* IMU samples kept for the graph (~3.2 s at 50 Hz) */
    TAP_PROBE_RECENT = 6,      /* last spikes listed on the overlay */
};

typedef struct {
    float base_x, base_y, base_z;   /* slow gravity estimate */
    float prev_x, prev_y, prev_z;
    bool primed;
    uint32_t samples;

    /* spike tracking */
    bool in_spike;
    uint16_t spike_len;       /* samples above the release level */
    uint32_t spike_start;
    float spike_peak;
    float noise;              /* smoothed jolt between spikes */

    /* double-tap state */
    bool first_pending;
    uint32_t first_start;
    uint32_t last_tap_start;
    uint32_t lockout_until;
    uint32_t taps;
    uint32_t doubles;

    /* overlay data */
    float history[TAP_PROBE_HISTORY];
    uint16_t head;
    float recent[TAP_PROBE_RECENT];   /* spike peaks, newest first */
} tap_probe_t;

void tap_probe_reset(tap_probe_t *p);
/* Feed one accelerometer sample in g (Board IMU worker, every 20 ms).
 * Returns true exactly once per detected double tap. */
bool tap_probe_feed(tap_probe_t *p, float x, float y, float z);
/* Draw the measurement overlay (only when TAP_PROBE_OVERLAY is 1). */
void tap_probe_draw(const tap_probe_t *p);
