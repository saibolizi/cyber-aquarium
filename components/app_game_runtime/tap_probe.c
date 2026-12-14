// SPDX-License-Identifier: Apache-2.0
/* Prism double-tap detector: see private/tap_probe.h. Every spike is logged
 * with its classification so thresholds can be retuned from the device log. */
#include <math.h>
#include <string.h>
#include "private/tap_probe.h"
#include "private/game_config.h"
#if TAP_PROBE_OVERLAY
#include "raylib_lite_raylib.h"
#endif

#ifdef ESP_PLATFORM
#include "esp_log.h"
static const char *TAG = "tap_probe";
#endif

#define SAMPLE_MS 20                 /* Board IMU worker period */
#define BASE_ALPHA 0.08f             /* gravity low-pass per sample */
#define NOISE_ALPHA 0.05f
#define TAP_ON_G 0.04f               /* a spike starts above this (~20x still noise) */
#define TAP_OFF_G 0.02f              /* ... and ends below this */
#define GRAPH_FULL_G 0.5f            /* overlay graph top */
#define NOISE_LOG_SAMPLES 500        /* log the noise floor every ~10 s */

/* Timing in IMU samples (20 ms each). */
enum {
    TAP_MAX_SAMPLES = 8,     /* longer spikes are the board moving, not a tap */
    ECHO_SAMPLES = 5,        /* ringing within 100 ms belongs to the same tap */
    DOUBLE_MIN_SAMPLES = 6,  /* second tap 120 ms ... */
    DOUBLE_MAX_SAMPLES = 25, /* ... to 500 ms after the first */
    LOCKOUT_SAMPLES = 30,    /* quiet 600 ms after a double tap or movement */
};

void tap_probe_reset(tap_probe_t *p)
{
    memset(p, 0, sizeof(*p));
}

static void log_spike(const tap_probe_t *p, const char *kind)
{
#ifdef ESP_PLATFORM
    ESP_LOGI(TAG, "%s peak=%.3fg len=%ums t=%lums noise=%.4fg", kind,
             (double)p->spike_peak, (unsigned)(p->spike_len * SAMPLE_MS),
             (unsigned long)(p->spike_start * SAMPLE_MS), (double)p->noise);
#else
    (void)p;
    (void)kind;
#endif
}

/* A spike just ended. Returns true when it completes a double tap. */
static bool on_spike_end(tap_probe_t *p)
{
    memmove(&p->recent[1], &p->recent[0], sizeof(p->recent[0]) * (TAP_PROBE_RECENT - 1));
    p->recent[0] = p->spike_peak;

    const uint32_t start = p->spike_start;
    if (p->spike_len > TAP_MAX_SAMPLES) {
        p->first_pending = false;
        p->lockout_until = p->samples + LOCKOUT_SAMPLES;
        log_spike(p, "move");
        return false;
    }
    if (p->samples < p->lockout_until) {
        log_spike(p, "locked");
        return false;
    }
    if (p->taps && start - p->last_tap_start < ECHO_SAMPLES) {
        log_spike(p, "echo");
        return false;
    }
    p->taps++;
    p->last_tap_start = start;
    const uint32_t gap = start - p->first_start;
    if (p->first_pending && gap >= DOUBLE_MIN_SAMPLES && gap <= DOUBLE_MAX_SAMPLES) {
        p->first_pending = false;
        p->doubles++;
        p->lockout_until = p->samples + LOCKOUT_SAMPLES;
        log_spike(p, "DOUBLE");
        return true;
    }
    p->first_pending = true;
    p->first_start = start;
    log_spike(p, "tap");
    return false;
}

bool tap_probe_feed(tap_probe_t *p, float x, float y, float z)
{
    if (!p->primed) {
        p->base_x = p->prev_x = x;
        p->base_y = p->prev_y = y;
        p->base_z = p->prev_z = z;
        p->primed = true;
    }
    /* Jolt: the larger of the deviation from gravity and the step from the
     * previous sample; a tap is short, so both catch it. */
    const float dx = x - p->base_x, dy = y - p->base_y, dz = z - p->base_z;
    const float sx = x - p->prev_x, sy = y - p->prev_y, sz = z - p->prev_z;
    const float jolt = fmaxf(sqrtf(dx * dx + dy * dy + dz * dz),
                             sqrtf(sx * sx + sy * sy + sz * sz));
    p->prev_x = x;
    p->prev_y = y;
    p->prev_z = z;
    p->base_x += (x - p->base_x) * BASE_ALPHA;
    p->base_y += (y - p->base_y) * BASE_ALPHA;
    p->base_z += (z - p->base_z) * BASE_ALPHA;

    p->history[p->head] = jolt;
    p->head = (uint16_t)((p->head + 1) % TAP_PROBE_HISTORY);
    p->samples++;

    bool fired = false;
    if (p->in_spike) {
        p->spike_peak = fmaxf(p->spike_peak, jolt);
        if (jolt < TAP_OFF_G) {
            p->in_spike = false;
            fired = on_spike_end(p);
        } else if (p->spike_len < UINT16_MAX) {
            p->spike_len++;
        }
    } else if (jolt >= TAP_ON_G) {
        p->in_spike = true;
        p->spike_start = p->samples;
        p->spike_len = 1;
        p->spike_peak = jolt;
    } else {
        p->noise += (jolt - p->noise) * NOISE_ALPHA;
    }
    /* A lone first tap expires. */
    if (p->first_pending && p->samples - p->first_start > DOUBLE_MAX_SAMPLES) {
        p->first_pending = false;
    }
#ifdef ESP_PLATFORM
    if (p->samples % NOISE_LOG_SAMPLES == 0) {
        ESP_LOGI(TAG, "samples=%lu noise=%.4fg taps=%lu doubles=%lu",
                 (unsigned long)p->samples, (double)p->noise,
                 (unsigned long)p->taps, (unsigned long)p->doubles);
    }
#endif
    return fired;
}

#if TAP_PROBE_OVERLAY
/* ------------------------------------------------------------ 3x5 font */

typedef struct {
    char c;
    uint8_t rows[5];   /* 3 bits per row, MSB = left */
} glyph_t;

static const glyph_t GLYPHS[] = {
    {'0', {7, 5, 5, 5, 7}}, {'1', {2, 6, 2, 2, 7}}, {'2', {7, 1, 7, 4, 7}},
    {'3', {7, 1, 7, 1, 7}}, {'4', {5, 5, 7, 1, 1}}, {'5', {7, 4, 7, 1, 7}},
    {'6', {7, 4, 7, 5, 7}}, {'7', {7, 1, 1, 1, 1}}, {'8', {7, 5, 7, 5, 7}},
    {'9', {7, 5, 7, 1, 7}}, {'.', {0, 0, 0, 0, 2}}, {'P', {7, 5, 7, 4, 4}},
    {'N', {7, 5, 5, 5, 5}}, {'F', {7, 4, 6, 4, 4}}, {'H', {5, 5, 7, 5, 5}},
    {'Z', {7, 1, 2, 4, 7}}, {'M', {5, 7, 7, 5, 5}}, {'S', {7, 4, 7, 1, 7}},
    {'G', {7, 4, 5, 5, 7}}, {'-', {0, 0, 7, 0, 0}},
};

static void draw_text(int x, int y, int scale, const char *text, Color color)
{
    for (; *text; ++text, x += 4 * scale) {
        for (size_t g = 0; g < sizeof(GLYPHS) / sizeof(GLYPHS[0]); ++g) {
            if (GLYPHS[g].c != *text) {
                continue;
            }
            for (int r = 0; r < 5; ++r) {
                for (int b = 0; b < 3; ++b) {
                    if (GLYPHS[g].rows[r] & (4 >> b)) {
                        DrawRectangle(x + b * scale, y + r * scale, scale, scale, color);
                    }
                }
            }
            break;
        }
    }
}

/* "0.123" with three decimals, clamped to 9.999. */
static void fmt_g(char *out, float g)
{
    int milli = (int)(fminf(fmaxf(g, 0.0f), 9.999f) * 1000.0f + 0.5f);
    out[0] = (char)('0' + milli / 1000);
    out[1] = '.';
    out[2] = (char)('0' + milli / 100 % 10);
    out[3] = (char)('0' + milli / 10 % 10);
    out[4] = (char)('0' + milli % 10);
    out[5] = '\0';
}

static void fmt_uint(char *out, uint32_t v, int digits)
{
    out[digits] = '\0';
    for (int i = digits - 1; i >= 0; --i, v /= 10) {
        out[i] = (char)('0' + v % 10);
    }
}

void tap_probe_draw(const tap_probe_t *p)
{
    const int top = 300, graph_h = 90, base = top + 64 + graph_h;
    const Color panel = {0, 0, 0, 200};
    const Color bar = {80, 220, 255, 255};
    const Color hot = {255, 200, 60, 255};
    const Color line = {255, 80, 80, 255};
    const Color text = {230, 230, 230, 255};
    DrawRectangle(0, top, GAME_WIDTH, GAME_HEIGHT - top, panel);

    /* Row 1: P = peak in the graph window, N = spike count, F = noise floor. */
    float peak = 0.0f;
    for (int i = 0; i < TAP_PROBE_HISTORY; ++i) {
        peak = fmaxf(peak, p->history[i]);
    }
    char buf[8];
    draw_text(12, top + 8, 4, "P", text);
    fmt_g(buf, peak);
    draw_text(36, top + 8, 4, buf, hot);
    draw_text(168, top + 8, 4, "N", text);
    fmt_uint(buf, p->taps % 1000, 3);
    draw_text(192, top + 8, 4, buf, hot);
    draw_text(276, top + 8, 4, "F", text);
    fmt_g(buf, p->noise);
    draw_text(300, top + 8, 4, buf, text);

    /* Row 2: the last spikes, newest first. */
    for (int i = 0; i < TAP_PROBE_RECENT; ++i) {
        fmt_g(buf, p->recent[i]);
        draw_text(12 + i * 78, top + 38, 3, buf, i == 0 ? hot : text);
    }

    /* Graph: one 3 px bar per sample, oldest on the left. */
    for (int i = 0; i < TAP_PROBE_HISTORY; ++i) {
        const float v = p->history[(p->head + i) % TAP_PROBE_HISTORY];
        int h = (int)(fminf(v / GRAPH_FULL_G, 1.0f) * graph_h + 0.5f);
        if (h < 1) {
            h = 1;
        }
        DrawRectangle(i * 3, base - h, 2, h, v >= TAP_ON_G ? hot : bar);
    }
    const int y_on = base - (int)(TAP_ON_G / GRAPH_FULL_G * graph_h);
    DrawRectangle(0, y_on, GAME_WIDTH, 1, line);
}
#else
void tap_probe_draw(const tap_probe_t *p)
{
    (void)p;
}
#endif
