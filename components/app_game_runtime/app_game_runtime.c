// SPDX-License-Identifier: Apache-2.0
/* Scene manager for the prism display: a skylight aquarium and LED-dot
 * fireworks, switched with an edge swipe. The physical AI key drops food
 * (single click) or mirrors the picture top-to-bottom (double click) for a
 * prism placed the other way round, so its reflection reads correctly; a double
 * tap on the prism, sensed by the accelerometer, does the single-click action
 * so the prism need not be touched near the key. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "include/app_game_runtime.h"
/* Engine Host accepts source lists, not component include paths. Reference only
 * the model's public header so these translation units work on both targets. */
#include "../app_game/include/app_game.h"
#include "private/aquarium.h"
#include "private/butterfly.h"
#include "private/icefish.h"
#include "private/game_config.h"
#include "private/tap_probe.h"
#include "raylib_lite_raylib.h"

#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#endif

enum { SCENE_AQUARIUM, SCENE_ICEFISH, SCENE_BUTTERFLY, SCENE_FIREWORKS, SCENE_COUNT };
enum { PENDING_NONE, PENDING_NEXT_SCENE, PENDING_PREV_SCENE, PENDING_VIEW };

typedef struct {
    app_game_handle_t fireworks;
    aquarium_t *aquarium;
    butterfly_t *butterfly;
    icefish_t *icefish;
    uint32_t tick;
    uint8_t scene;
    bool flipped;
    bool paused;

    uint8_t pending;   /* action applied at the dark point of a fade */
    uint8_t fade;      /* 0 = clear, FADE_TICKS = black */
    bool fading_out;
    uint16_t dots;     /* scene indicator countdown */

    bool touch_down;
    bool touch_edge;
    bool touch_long_done;
    int16_t touch_x0, touch_y0, touch_x, touch_y;
    uint32_t touch_tick;
    int touch_travel;

    bool key_down;
    bool click_pending;
    uint32_t key_tick;
    uint32_t click_tick;
    uint32_t clicks;
    uint32_t double_clicks;
    bool gpio_ready;

    tap_probe_t tap;       /* prism double-tap detector */
    bool tap_pending;      /* a double tap waits for the next update */
    uint8_t tap_flash;     /* feedback ring countdown */
    uint32_t prism_taps;

    int64_t perf_sum_us, perf_last_us, perf_gap_sum_us;
    uint32_t perf_frames;
} host_state_t;

/* ------------------------------------------------------------ fireworks */

/* Pure black around the dots so the prism only shows light. */
static const Color FW_BACKGROUND = {0, 0, 0, 255};
static const Color DOT_OFF = {6, 9, 26, 255};
#define DOT_PITCH (GAME_WIDTH / APP_GAME_GRID)
#define DOT_RADIUS_OFF 3.6f
#define DOT_RADIUS_MIN 4.0f
#define DOT_RADIUS_MAX 5.6f
/* Light below this level shows the unlit dot. */
#define DOT_THRESHOLD 0.035f

static unsigned char to_byte(float v)
{
    return (unsigned char)(v <= 0.0f ? 0 : (v >= 1.0f ? 255 : v * 255.0f + 0.5f));
}

/* Saturating tone map: colors keep their hue up to 1.0, then the excess
 * energy bleeds into the other channels so the hottest dots turn white. */
static Color tone_map(const app_game_light_t *l, float *out_level)
{
    float r = l->r;
    float g = l->g;
    float b = l->b;
    const float peak = fmaxf(r, fmaxf(g, b));
    *out_level = peak;
    if (peak > 1.0f) {
        const float excess = fminf(peak - 1.0f, 1.5f) * 0.45f;
        r += excess;
        g += excess;
        b += excess;
    }
    /* Soft gamma lifts faint trails so they read on the dark panel. */
    return (Color) {
        to_byte(sqrtf(fminf(r, 1.0f)) * 0.15f + fminf(r, 1.0f) * 0.85f + DOT_OFF.r / 255.0f),
        to_byte(sqrtf(fminf(g, 1.0f)) * 0.15f + fminf(g, 1.0f) * 0.85f + DOT_OFF.g / 255.0f),
        to_byte(sqrtf(fminf(b, 1.0f)) * 0.15f + fminf(b, 1.0f) * 0.85f + DOT_OFF.b / 255.0f),
        255
    };
}

static void draw_led_grid(const app_game_light_t *light)
{
    if (!light) {
        return;
    }
    const int origin = (GAME_WIDTH - DOT_PITCH * APP_GAME_GRID) / 2 + DOT_PITCH / 2;
    for (int row = 0; row < APP_GAME_GRID; ++row) {
        const int cy = origin + row * DOT_PITCH;
        for (int col = 0; col < APP_GAME_GRID; ++col) {
            const int cx = origin + col * DOT_PITCH;
            float level = 0.0f;
            const Color color = tone_map(&light[row * APP_GAME_GRID + col], &level);
            if (level < DOT_THRESHOLD) {
                DrawCircle(cx, cy, DOT_RADIUS_OFF, DOT_OFF);
                continue;
            }
            const float grow = fminf(level, 1.0f);
            DrawCircle(cx, cy, DOT_RADIUS_MIN + (DOT_RADIUS_MAX - DOT_RADIUS_MIN) * grow, color);
        }
    }
}

/* ---------------------------------------------------------- preferences */

static void prefs_load(host_state_t *s)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("aquafw", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v;
    if (nvs_get_u8(h, "flip", &v) == ESP_OK) {
        s->flipped = v != 0;
    }
    if (nvs_get_u8(h, "scene", &v) == ESP_OK && v < SCENE_COUNT) {
        s->scene = v;
    }
    nvs_close(h);
#else
    (void)s;
#endif
}

static void prefs_save(const host_state_t *s)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("aquafw", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "flip", s->flipped ? 1 : 0);
    nvs_set_u8(h, "scene", s->scene);
    nvs_commit(h);
    nvs_close(h);
#else
    (void)s;
#endif
}

/* -------------------------------------------------------------- actions */

static void begin_fade(host_state_t *s, uint8_t action)
{
    if (s->pending != PENDING_NONE) {
        return;
    }
    s->pending = action;
    s->fading_out = true;
}

static void apply_pending(host_state_t *s)
{
    switch (s->pending) {
    case PENDING_NEXT_SCENE:
    case PENDING_PREV_SCENE:
        s->scene = (uint8_t)((s->scene + (s->pending == PENDING_NEXT_SCENE ? 1 : SCENE_COUNT - 1))
                             % SCENE_COUNT);
        s->dots = DOTS_TICKS;
        aquarium_set_touch(s->aquarium, false, 0.0f, 0.0f);
        butterfly_set_touch(s->butterfly, false, 0.0f, 0.0f);
        icefish_set_touch(s->icefish, false, 0.0f, 0.0f);
        app_game_set_pointer(s->fireworks, 0, 0, false);
        prefs_save(s);
        break;
    case PENDING_VIEW:
        aquarium_toggle_view(s->aquarium);
        break;
    default:
        break;
    }
    s->pending = PENDING_NONE;
}

/* The key's x in logical (content) coordinates. The flip mirrors only the
 * vertical axis, so the key keeps its x. */
static int key_content_x(const host_state_t *s)
{
    (void)s;
    return AI_KEY_SCREEN_X;
}

static void on_single_click(host_state_t *s)
{
    s->clicks++;
    if (s->scene == SCENE_AQUARIUM) {
        aquarium_drop_food(s->aquarium, (float)key_content_x(s) / GAME_WIDTH);
    } else if (s->scene == SCENE_BUTTERFLY) {
        butterfly_next_skin(s->butterfly);
    } else if (s->scene == SCENE_ICEFISH) {
        icefish_click(s->icefish, (float)key_content_x(s) / GAME_WIDTH);
    } else {
        app_game_set_pointer(s->fireworks, key_content_x(s), GAME_HEIGHT / 3, true);
        app_game_set_pointer(s->fireworks, key_content_x(s), GAME_HEIGHT / 3, false);
    }
}

static void on_double_click(host_state_t *s)
{
    s->double_clicks++;
    s->flipped = !s->flipped;
    prefs_save(s);
}

static void key_event(host_state_t *s, bool pressed)
{
    if (pressed == s->key_down) {
        return;
    }
    s->key_down = pressed;
    if (pressed) {
        s->key_tick = s->tick;
        return;
    }
    if (s->tick - s->key_tick > CLICK_MAX_TICKS) {
        s->click_pending = false;
        return;
    }
    if (s->click_pending && s->tick - s->click_tick <= DOUBLE_CLICK_TICKS) {
        s->click_pending = false;
        on_double_click(s);
    } else {
        s->click_pending = true;
        s->click_tick = s->tick;
    }
}

static void poll_key(host_state_t *s)
{
#ifdef ESP_PLATFORM
    if (s->gpio_ready) {
        key_event(s, gpio_get_level(AI_KEY_GPIO) == 0);
    }
#endif
    if (s->click_pending && !s->key_down && s->tick - s->click_tick > DOUBLE_CLICK_TICKS) {
        s->click_pending = false;
        on_single_click(s);
    }
}

static void init_key(host_state_t *s)
{
#ifdef ESP_PLATFORM
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << AI_KEY_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    s->gpio_ready = gpio_config(&config) == ESP_OK;
    /* A key still held from boot must not count as a press. */
    s->key_down = s->gpio_ready && gpio_get_level(AI_KEY_GPIO) == 0;
#else
    (void)s;
#endif
}

/* -------------------------------------------------------------- touch */

static void on_pointer(host_state_t *s, int x, int y, bool pressed)
{
    if (s->flipped) {
        y = GAME_HEIGHT - 1 - y;
    }
    if (pressed && !s->touch_down) {
        s->touch_down = true;
        s->touch_x0 = s->touch_x = (int16_t)x;
        s->touch_y0 = s->touch_y = (int16_t)y;
        s->touch_tick = s->tick;
        s->touch_travel = 0;
        s->touch_long_done = false;
        s->touch_edge = x < EDGE_ZONE || x >= GAME_WIDTH - EDGE_ZONE;
    } else if (pressed) {
        s->touch_x = (int16_t)x;
        s->touch_y = (int16_t)y;
        const int dx = x - s->touch_x0, dy = y - s->touch_y0;
        const int travel = (int)sqrtf((float)(dx * dx + dy * dy));
        if (travel > s->touch_travel) {
            s->touch_travel = travel;
        }
    } else if (s->touch_down) {
        s->touch_down = false;
        const int dx = x - s->touch_x0, dy = y - s->touch_y0;
        if (s->touch_edge && abs(dx) >= EDGE_SWIPE_MIN && abs(dx) > abs(dy)) {
            begin_fade(s, dx < 0 ? PENDING_NEXT_SCENE : PENDING_PREV_SCENE);
        }
        aquarium_set_touch(s->aquarium, false, 0.0f, 0.0f);
        butterfly_set_touch(s->butterfly, false, 0.0f, 0.0f);
        icefish_set_touch(s->icefish, false, 0.0f, 0.0f);
        app_game_set_pointer(s->fireworks, x, y, false);
        return;
    } else {
        return;
    }
    if (s->touch_edge) {
        return;
    }
    if (s->scene == SCENE_AQUARIUM) {
        aquarium_set_touch(s->aquarium, true, (float)x / GAME_WIDTH, (float)y / GAME_HEIGHT);
    } else if (s->scene == SCENE_BUTTERFLY) {
        butterfly_set_touch(s->butterfly, true, (float)x / GAME_WIDTH, (float)y / GAME_HEIGHT);
    } else if (s->scene == SCENE_ICEFISH) {
        icefish_set_touch(s->icefish, true, (float)x / GAME_WIDTH, (float)y / GAME_HEIGHT);
    } else {
        app_game_set_pointer(s->fireworks, x, y, true);
    }
}

static void poll_long_press(host_state_t *s)
{
    if (!s->touch_down || s->touch_edge || s->touch_long_done) {
        return;
    }
    if (s->tick - s->touch_tick >= LONG_PRESS_TICKS && s->touch_travel <= LONG_PRESS_SLOP) {
        s->touch_long_done = true;
        if (s->scene == SCENE_AQUARIUM) {
            begin_fade(s, PENDING_VIEW);
        } else if (s->scene == SCENE_BUTTERFLY) {
            butterfly_long_press(s->butterfly);
        }
    }
}

/* ------------------------------------------------------------ module ABI */

static int initialize(void *value, const char *asset_root)
{
    (void)asset_root;
    host_state_t *state = value;
    const app_game_config_t config = {GAME_WIDTH, GAME_HEIGHT, 0};
    if (app_game_create(&config, &state->fireworks) != APP_GAME_OK) {
        return -1;
    }
    state->aquarium = aquarium_create(0x5eed1234U);
    state->butterfly = butterfly_create(0xb077e4f1U);
    state->icefish = icefish_create(0x1cef15edU);
    if (!state->aquarium || !state->butterfly || !state->icefish) {
        aquarium_destroy(state->aquarium);
        butterfly_destroy(state->butterfly);
        icefish_destroy(state->icefish);
        state->aquarium = NULL;
        state->butterfly = NULL;
        state->icefish = NULL;
        app_game_destroy(&state->fireworks);
        return -1;
    }
    prefs_load(state);
    init_key(state);
    tap_probe_reset(&state->tap);
    state->dots = DOTS_TICKS;
    InitWindow(GAME_WIDTH, GAME_HEIGHT, GAME_NAME);
    SetTargetFPS(GAME_TICK_HZ);
    return 0;
}

static void shutdown(void *value)
{
    host_state_t *state = value;
    aquarium_destroy(state->aquarium);
    state->aquarium = NULL;
    butterfly_destroy(state->butterfly);
    state->butterfly = NULL;
    icefish_destroy(state->icefish);
    state->icefish = NULL;
    app_game_destroy(&state->fireworks);
}

static void input(void *value, const raylib_lite_game_input_v1_t *event)
{
    host_state_t *state = value;
    if (!event) {
        return;
    }
    if (event->type == RAYLIB_LITE_GAME_INPUT_POINTER && event->track_id == 0) {
        on_pointer(state, event->x, event->y, event->pressed);
    } else if (event->type == RAYLIB_LITE_GAME_INPUT_CONTROL) {
        switch (event->code) {
        case RAYLIB_LITE_GAME_CONTROL_PAUSE: state->paused = true; break;
        case RAYLIB_LITE_GAME_CONTROL_RESUME: state->paused = false; break;
        case RAYLIB_LITE_GAME_CONTROL_RESET: app_game_reset(state->fireworks); break;
        default: break;
        }
        app_game_set_paused(state->fireworks, state->paused);
    } else if (event->type == RAYLIB_LITE_GAME_INPUT_IMU) {
        if (tap_probe_feed(&state->tap, event->value_x, event->value_y, event->value_z)) {
            state->tap_pending = true;
        }
    } else if (event->type == RAYLIB_LITE_GAME_INPUT_ACTION) {
        if (event->code == GAME_ACTION_AI_KEY) {
            key_event(state, event->pressed);
        } else if (event->pressed && event->code == GAME_ACTION_RESET) {
            app_game_reset(state->fireworks);
        } else if (event->pressed && event->code == GAME_ACTION_PAUSE) {
            state->paused = !state->paused;
            app_game_set_paused(state->fireworks, state->paused);
        }
    }
}

static void update(void *value)
{
    host_state_t *s = value;
    if (s->paused) {
        return;
    }
    s->tick++;
    poll_key(s);
    poll_long_press(s);
    if (s->tap_pending) {
        s->tap_pending = false;
        s->prism_taps++;
        s->tap_flash = TAP_FLASH_TICKS;
        on_single_click(s);
    } else if (s->tap_flash) {
        s->tap_flash--;
    }
    if (s->fading_out) {
        if (++s->fade >= FADE_TICKS) {
            apply_pending(s);
            s->fading_out = false;
        }
    } else if (s->fade) {
        s->fade--;
    }
    if (s->dots) {
        s->dots--;
    }
    if (s->scene == SCENE_AQUARIUM) {
        aquarium_update(s->aquarium);
    } else if (s->scene == SCENE_BUTTERFLY) {
        butterfly_update(s->butterfly);
    } else if (s->scene == SCENE_ICEFISH) {
        icefish_update(s->icefish);
    } else {
        app_game_update(s->fireworks);
    }
}

static void draw_scene_dots(const host_state_t *s)
{
    if (!s->dots) {
        return;
    }
    const float alpha = fminf(1.0f, s->dots / 15.0f);
    const int spacing = 20;
    const int x0 = GAME_WIDTH / 2 - (SCENE_COUNT - 1) * spacing / 2;
    for (int i = 0; i < SCENE_COUNT; ++i) {
        const bool on = i == s->scene;
        const Color c = {255, 255, 255, (unsigned char)((on ? 230.0f : 80.0f) * alpha)};
        DrawCircle(x0 + i * spacing, GAME_HEIGHT - 34, on ? 5.0f : 4.0f, c);
    }
}

/* Brief expanding ring that confirms a recognised prism double tap. */
static void draw_tap_flash(const host_state_t *s)
{
    if (!s->tap_flash) {
        return;
    }
    const float t = 1.0f - (float)s->tap_flash / TAP_FLASH_TICKS;
    const Color c = {170, 230, 255, (unsigned char)(220.0f * (1.0f - t))};
    DrawPolyLinesEx((Vector2){GAME_WIDTH / 2.0f, GAME_HEIGHT - 34.0f}, 32,
                    8.0f + 22.0f * t, 0.0f, 2.5f, c);
}

/* Prism glass reflects the screen, which mirrors it. A prism facing the
 * viewer the other way sees the picture upside down; a 180-degree rotation
 * turns it upright but leaves it mirrored (text reads backwards), so the flip
 * is a top-to-bottom mirror: upright and readable in the reflection. */
static void mirror_framebuffer_vertical(void)
{
    int w = 0, h = 0;
    size_t stride = 0;
    uint16_t *fb = raylib_lite_raylib_get_framebuffer(&w, &h, &stride);
    if (!fb || w <= 0 || h <= 0) {
        return;
    }
    for (int y = 0; y < h / 2; ++y) {
        uint16_t *a = fb + (size_t)y * stride;
        uint16_t *b = fb + (size_t)(h - 1 - y) * stride;
        for (int x = 0; x < w; ++x) {
            const uint16_t t = a[x];
            a[x] = b[x];
            b[x] = t;
        }
    }
}

#ifdef ESP_PLATFORM
/* Logs the frame rate every PERF_FRAMES frames on the board. */
#define PERF_FRAMES 150
static void perf_note(host_state_t *s, int64_t t0)
{
    static const char *const NAMES[SCENE_COUNT] = {"aquarium", "icefish", "butterfly", "fireworks"};
    const int64_t t1 = esp_timer_get_time();
    if (s->perf_last_us) {
        s->perf_gap_sum_us += t0 - s->perf_last_us;
    }
    s->perf_last_us = t0;
    s->perf_sum_us += t1 - t0;
    if (++s->perf_frames == PERF_FRAMES) {
        ESP_LOGI("perf", "scene=%s render_avg=%lldus fps=%.1f", NAMES[s->scene], s->perf_sum_us / PERF_FRAMES,
                 PERF_FRAMES * 1.0e6 / (double)(s->perf_gap_sum_us ? s->perf_gap_sum_us : 1));
        s->perf_frames = 0;
        s->perf_sum_us = s->perf_gap_sum_us = 0;
    }
}
#endif

static int render(void *value)
{
#ifdef ESP_PLATFORM
    const int64_t perf_t0 = esp_timer_get_time();
#endif
    host_state_t *s = value;
    if (!s->fireworks || !s->aquarium || !s->butterfly || !s->icefish) {
        return -1;
    }
    BeginDrawing();
    if (!raylib_lite_raylib_frame_available()) {
        EndDrawing();
        return -1;
    }
    if (s->scene == SCENE_AQUARIUM) {
        int w = 0, h = 0;
        size_t stride = 0;
        uint16_t *fb = raylib_lite_raylib_get_framebuffer(&w, &h, &stride);
        if (fb && w >= AQ_RES && h >= AQ_RES) {
            aquarium_render(s->aquarium);
            aquarium_blit(s->aquarium, fb, stride);
        } else {
            ClearBackground(FW_BACKGROUND);
        }
    } else if (s->scene == SCENE_BUTTERFLY) {
        int w = 0, h = 0;
        size_t stride = 0;
        uint16_t *fb = raylib_lite_raylib_get_framebuffer(&w, &h, &stride);
        if (fb && w >= BF_RES && h >= BF_RES) {
            butterfly_render(s->butterfly);
            butterfly_blit(s->butterfly, fb, stride);
        } else {
            ClearBackground(FW_BACKGROUND);
        }
    } else if (s->scene == SCENE_ICEFISH) {
        int w = 0, h = 0;
        size_t stride = 0;
        uint16_t *fb = raylib_lite_raylib_get_framebuffer(&w, &h, &stride);
        if (fb && w >= IF_RES && h >= IF_RES) {
            icefish_render(s->icefish);
            icefish_blit(s->icefish, fb, stride);
        } else {
            ClearBackground(FW_BACKGROUND);
        }
    } else {
        ClearBackground(FW_BACKGROUND);
        draw_led_grid(app_game_light(s->fireworks));
    }
    draw_scene_dots(s);
    draw_tap_flash(s);
    tap_probe_draw(&s->tap);
    if (s->fade) {
        const Color veil = {0, 0, 0, (unsigned char)(255 * s->fade / FADE_TICKS)};
        DrawRectangle(0, 0, GAME_WIDTH, GAME_HEIGHT, veil);
    }
    if (s->flipped) {
        mirror_framebuffer_vertical();
    }
    EndDrawing();
#ifdef ESP_PLATFORM
    perf_note(s, perf_t0);
#endif
    return 0;
}

static uint32_t state_hash(const void *value)
{
    const host_state_t *s = value;
    const app_game_snapshot_t fw = app_game_read(s->fireworks);
    const aquarium_stats_t aq = aquarium_stats(s->aquarium);
    /* Hash named fields, avoiding platform-dependent struct padding. */
    uint32_t hash = s->tick;
    hash = hash * 31U + s->scene;
    hash = hash * 31U + s->flipped;
    hash = hash * 31U + fw.particles;
    hash = hash * 31U + fw.launches;
    hash = hash * 31U + aq.food;
    hash = hash * 31U + aq.back_view;
    hash = hash * 31U + butterfly_stats(s->butterfly).skin;
    return hash * 31U + s->clicks * 7U + s->double_clicks;
}

static int state_json(const void *value, char *output, size_t capacity)
{
    if (!output || !capacity) {
        return -1;
    }
    const host_state_t *s = value;
    const app_game_snapshot_t fw = app_game_read(s->fireworks);
    const aquarium_stats_t aq = aquarium_stats(s->aquarium);
    const butterfly_stats_t bf = butterfly_stats(s->butterfly);
    static const char *const SCENE_NAMES[SCENE_COUNT] = {"aquarium", "icefish", "butterfly", "fireworks"};
    int size = snprintf(output, capacity,
                        "{\"phase\":\"%s\",\"tick\":%lu,\"scene\":\"%s\",\"flipped\":%s,"
                        "\"back_view\":%s,\"touch\":%s,\"fish\":%u,\"food\":%u,\"ripples\":%u,"
                        "\"skin\":%u,\"swarm\":%s,\"bf_touch\":%s,\"particles\":%u,\"launches\":%lu,\"clicks\":%lu,\"double_clicks\":%lu,\"prism_taps\":%lu,"
                        "\"state_hash\":\"%08lx\"}",
                        s->paused ? "paused" : "running", (unsigned long)s->tick,
                        SCENE_NAMES[s->scene],
                        s->flipped ? "true" : "false", aq.back_view ? "true" : "false",
                        aq.touch ? "true" : "false", (unsigned)aq.fish, (unsigned)aq.food,
                        (unsigned)aq.ripples, (unsigned)bf.skin, bf.swarm ? "true" : "false",
                        bf.touch ? "true" : "false", (unsigned)fw.particles, (unsigned long)fw.launches,
                        (unsigned long)s->clicks, (unsigned long)s->double_clicks,
                        (unsigned long)s->prism_taps, (unsigned long)state_hash(value));
    return size < 0 || (size_t)size >= capacity ? -1 : size;
}

static const raylib_lite_game_module_v1_t s_module = {
    .descriptor = {
        RAYLIB_LITE_GAME_MODULE_ABI_V1, GAME_NAME, GAME_NAME,
        GAME_WIDTH, GAME_HEIGHT, GAME_TICK_HZ, 1
    },
    .state_size = sizeof(host_state_t),
    .initialize = initialize, .shutdown = shutdown, .input = input,
    .update = update, .render = render,
    .state_hash = state_hash, .state_json = state_json,
};

const raylib_lite_game_module_v1_t *app_game_runtime_module(void)
{
    return &s_module;
}
