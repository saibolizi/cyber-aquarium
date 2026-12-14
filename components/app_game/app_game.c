// SPDX-License-Identifier: Apache-2.0
/* Pixel fireworks model: rockets rise, burst into sparks, and every particle
 * paints a decaying light field on an LED-dot grid. Units are grid cells and
 * fixed ticks, so the simulation is identical on Host and device. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "include/app_game.h"

#define CELLS (APP_GAME_GRID * APP_GAME_GRID)
#define MAX_PARTICLES 900
#define DEFAULT_SEED 0x2468ACE1u

/* Light field persistence per tick: lower values give shorter streaks. */
#define FIELD_DECAY 0.74f
/* Path sampling step in cells when painting a particle's motion streak. */
#define STREAK_STEP 0.5f
/* Total tail light relative to the head. */
#define STREAK_TAIL 0.9f

#define ROCKET_GRAVITY 0.040f
#define SPARK_GRAVITY 0.010f
/* Light a spark deposits per tick at birth; the field integrates ~5 ticks. */
#define SPARK_LIGHT 0.62f
/* Per-tick velocity retention: fast launch, quick slowdown = radial streaks. */
#define SPARK_DRAG 0.925f
#define LAUNCH_MIN_TICKS 14
#define LAUNCH_MAX_TICKS 40
#define MAX_AUTO_ROCKETS 2

typedef enum {
    KIND_ROCKET = 0,
    KIND_SPARK,
    KIND_GLITTER,   /* Twinkling, slow-falling spark (willow). */
} particle_kind_t;

typedef enum {
    BURST_PEONY = 0,
    BURST_RING,
    BURST_WILLOW,
    BURST_DUAL,
    BURST_COUNT,
} burst_kind_t;

typedef struct {
    float x, y;
    float vx, vy;
    float drag;
    float gravity;
    float brightness;
    uint16_t age;
    uint16_t life;
    uint8_t kind;
    uint8_t burst;   /* Rockets: burst style to explode into. */
    uint8_t color;   /* Palette index. */
    uint8_t color2;  /* Rockets: secondary palette for dual bursts. */
} particle_t;

typedef struct {
    float r, g, b;
} rgb_t;

/* Saturated firework colors; the bright cores bloom to white at render. */
static const rgb_t PALETTE[] = {
    {0.20f, 0.50f, 1.00f},  /* electric blue (reference look) */
    {0.35f, 0.85f, 1.00f},  /* cyan */
    {1.00f, 0.68f, 0.22f},  /* gold */
    {1.00f, 0.25f, 0.55f},  /* magenta */
    {0.35f, 1.00f, 0.45f},  /* green */
    {0.70f, 0.35f, 1.00f},  /* violet */
    {1.00f, 0.30f, 0.20f},  /* red */
    {0.85f, 0.90f, 1.00f},  /* silver */
};
#define PALETTE_SIZE (sizeof(PALETTE) / sizeof(PALETTE[0]))
#define ROCKET_COLOR 2  /* Warm gold trail. */

struct app_game {
    app_game_config_t config;
    app_game_snapshot_t state;
    uint32_t rng;
    uint32_t next_launch;
    bool was_down;
    uint16_t count;
    particle_t particles[MAX_PARTICLES];
    app_game_light_t light[CELLS];
};

static uint32_t rng_next(struct app_game *game)
{
    /* xorshift32: deterministic and portable. */
    uint32_t x = game->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    game->rng = x;
    return x;
}

static float rng_unit(struct app_game *game)
{
    return (float)(rng_next(game) >> 8) * (1.0f / 16777216.0f);
}

static float rng_range(struct app_game *game, float lo, float hi)
{
    return lo + (hi - lo) * rng_unit(game);
}

static particle_t *spawn(struct app_game *game)
{
    if (game->count >= MAX_PARTICLES) {
        return NULL;
    }
    particle_t *p = &game->particles[game->count++];
    memset(p, 0, sizeof(*p));
    return p;
}

static uint16_t rocket_count(const struct app_game *game)
{
    uint16_t n = 0;
    for (uint16_t i = 0; i < game->count; ++i) {
        n += game->particles[i].kind == KIND_ROCKET;
    }
    return n;
}

/* Launch from the bottom edge below x so the rocket apex lands near target_y. */
static void launch_rocket(struct app_game *game, float x, float target_y)
{
    particle_t *p = spawn(game);
    if (!p) {
        return;
    }
    const float start_y = (float)APP_GAME_GRID + 1.0f;
    const float height = start_y - target_y;
    p->x = x + rng_range(game, -2.0f, 2.0f);
    p->y = start_y;
    p->vy = -sqrtf(2.0f * ROCKET_GRAVITY * (height > 4.0f ? height : 4.0f));
    /* Drift so the apex arrives above the target column. */
    const float flight_ticks = -p->vy / ROCKET_GRAVITY;
    p->vx = (x - p->x) / flight_ticks;
    p->gravity = ROCKET_GRAVITY;
    p->drag = 1.0f;
    p->brightness = 0.55f;
    p->life = 400;
    p->kind = KIND_ROCKET;
    p->burst = (uint8_t)(rng_next(game) % BURST_COUNT);
    /* Half of the shells use the blue/cyan/silver family of the reference look. */
    static const uint8_t COOL[] = {0, 1, 7, 0};
    p->color = rng_unit(game) < 0.5f ? COOL[rng_next(game) % 4]
               : (uint8_t)(rng_next(game) % PALETTE_SIZE);
    p->color2 = (uint8_t)((p->color + 1 + rng_next(game) % (PALETTE_SIZE - 1)) % PALETTE_SIZE);
    ++game->state.launches;
}

static void add_spark(struct app_game *game, float x, float y, float angle, float speed,
                      uint8_t kind, uint8_t color, uint16_t life, float drag, float gravity)
{
    particle_t *p = spawn(game);
    if (!p) {
        return;
    }
    p->x = x;
    p->y = y;
    p->vx = cosf(angle) * speed;
    p->vy = sinf(angle) * speed;
    p->drag = drag;
    p->gravity = gravity;
    p->brightness = kind == KIND_GLITTER ? SPARK_LIGHT * 0.8f : SPARK_LIGHT;
    p->life = life;
    p->kind = kind;
    p->color = color;
}

static void burst(struct app_game *game, const particle_t *rocket)
{
    const float two_pi = 6.2831853f;
    const float size = rng_range(game, 0.95f, 1.3f);
    switch ((burst_kind_t)rocket->burst) {
    case BURST_RING: {
        const int n = 52;
        const float tilt = rng_range(game, 0.45f, 1.0f);
        for (int i = 0; i < n; ++i) {
            const float a = two_pi * (float)i / (float)n;
            particle_t *before = &game->particles[game->count];
            add_spark(game, rocket->x, rocket->y, a, 1.15f * size, KIND_SPARK, rocket->color,
                      (uint16_t)rng_range(game, 34, 46), SPARK_DRAG, SPARK_GRAVITY);
            if (game->count && before == &game->particles[game->count - 1]) {
                before->vy *= tilt;  /* Elliptical ring, like a tilted disc. */
            }
        }
        /* A few bright sparks in the middle. */
        for (int i = 0; i < 16; ++i) {
            add_spark(game, rocket->x, rocket->y, rng_range(game, 0, two_pi),
                      rng_range(game, 0.05f, 0.2f) * size, KIND_SPARK, 7,
                      (uint16_t)rng_range(game, 20, 30), 0.94f, SPARK_GRAVITY);
        }
        break;
    }
    case BURST_WILLOW: {
        const int n = 64;
        for (int i = 0; i < n; ++i) {
            add_spark(game, rocket->x, rocket->y, rng_range(game, 0, two_pi),
                      rng_range(game, 0.45f, 0.95f) * size, KIND_GLITTER, 2,
                      (uint16_t)rng_range(game, 60, 90), SPARK_DRAG, SPARK_GRAVITY * 0.7f);
        }
        break;
    }
    case BURST_DUAL:
    case BURST_PEONY:
    default: {
        const int n = 68;
        for (int i = 0; i < n; ++i) {
            /* Bias speeds toward the outer shell so the burst reads as a sphere. */
            const float speed = (0.7f + 0.3f * sqrtf(rng_unit(game))) * 1.25f * size;
            const uint8_t color = (rocket->burst == BURST_DUAL && (i & 1))
                                  ? rocket->color2 : rocket->color;
            add_spark(game, rocket->x, rocket->y, rng_range(game, 0, two_pi), speed,
                      KIND_SPARK, color, (uint16_t)rng_range(game, 34, 52), SPARK_DRAG,
                      SPARK_GRAVITY);
        }
        break;
    }
    }
}

static void paint(struct app_game *game, float x, float y, const rgb_t *c, float k)
{
    const int cx = (int)floorf(x + 0.5f);
    const int cy = (int)floorf(y + 0.5f);
    if (cx < 0 || cy < 0 || cx >= APP_GAME_GRID || cy >= APP_GAME_GRID) {
        return;
    }
    app_game_light_t *cell = &game->light[cy * APP_GAME_GRID + cx];
    cell->r += c->r * k;
    cell->g += c->g * k;
    cell->b += c->b * k;
}

/* Paint the segment travelled this tick so fast sparks leave continuous streaks. */
static void paint_streak(struct app_game *game, float x0, float y0, float x1, float y1,
                         const rgb_t *c, float k)
{
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len = sqrtf(dx * dx + dy * dy);
    int steps = (int)(len / STREAK_STEP);
    if (steps < 1) {
        steps = 1;
    }
    /* Most light goes to the head; the tail is a faint line toward the origin. */
    const float tail = k * STREAK_TAIL / (float)steps;
    for (int i = 1; i < steps; ++i) {
        const float t = (float)i / (float)steps;
        paint(game, x0 + dx * t, y0 + dy * t, c, tail * t);
    }
    paint(game, x1, y1, c, k);
}

static float particle_intensity(struct app_game *game, const particle_t *p)
{
    const float remaining = 1.0f - (float)p->age / (float)p->life;
    float k = p->brightness * powf(remaining, 1.3f);
    if (p->kind == KIND_GLITTER) {
        k *= rng_unit(game) < 0.35f ? 1.6f : 0.35f;  /* Twinkle. */
    } else if (p->kind == KIND_SPARK && remaining < 0.35f) {
        k *= rng_unit(game) < 0.5f ? 1.0f : 0.25f;   /* Crackle as it dies. */
    }
    return k;
}

static void step_particles(struct app_game *game)
{
    uint16_t i = 0;
    while (i < game->count) {
        particle_t *p = &game->particles[i];
        const float x0 = p->x;
        const float y0 = p->y;
        p->vx *= p->drag;
        p->vy = p->vy * p->drag + p->gravity;
        p->x += p->vx;
        p->y += p->vy;
        ++p->age;

        bool dead = p->age >= p->life || p->y > (float)APP_GAME_GRID + 3.0f
                    || p->x < -6.0f || p->x > (float)APP_GAME_GRID + 6.0f;
        if (p->kind == KIND_ROCKET) {
            const rgb_t *c = &PALETTE[ROCKET_COLOR];
            paint_streak(game, x0, y0, p->x, p->y, c, p->brightness);
            if (p->vy >= -0.04f) {
                const particle_t rocket = *p;
                /* Remove the rocket first so the burst can reuse its slot. */
                game->particles[i] = game->particles[--game->count];
                burst(game, &rocket);
                /* Flash at the burst point. */
                const rgb_t white = {1.0f, 1.0f, 1.0f};
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        paint(game, rocket.x + dx, rocket.y + dy, &white,
                              (dx || dy) ? 0.4f : 1.2f);
                    }
                }
                continue;
            }
        } else if (!dead) {
            paint_streak(game, x0, y0, p->x, p->y, &PALETTE[p->color],
                         particle_intensity(game, p));
        }
        if (dead) {
            game->particles[i] = game->particles[--game->count];
            continue;
        }
        ++i;
    }
}

static void schedule_launch(struct app_game *game)
{
    game->next_launch = game->state.tick
                        + (uint32_t)rng_range(game, LAUNCH_MIN_TICKS, LAUNCH_MAX_TICKS);
}

app_game_err_t app_game_create(const app_game_config_t *config, app_game_handle_t *ret_handle)
{
    if (!ret_handle) {
        return APP_GAME_INVALID_ARGUMENT;
    }
    *ret_handle = NULL;
    if (!config || !config->width || !config->height) {
        return APP_GAME_INVALID_ARGUMENT;
    }
    app_game_handle_t game = calloc(1, sizeof(*game));
    if (!game) {
        return APP_GAME_NO_MEMORY;
    }
    game->config = *config;
    app_game_reset(game);
    *ret_handle = game;
    return APP_GAME_OK;
}

void app_game_destroy(app_game_handle_t *handle)
{
    if (handle) {
        free(*handle);
        *handle = NULL;
    }
}

void app_game_reset(app_game_handle_t game)
{
    if (!game) {
        return;
    }
    game->state = (app_game_snapshot_t) {
        0
    };
    game->rng = game->config.seed ? game->config.seed : DEFAULT_SEED;
    game->count = 0;
    game->was_down = false;
    memset(game->light, 0, sizeof(game->light));
    game->next_launch = 4;  /* First firework almost immediately. */
}

void app_game_set_paused(app_game_handle_t game, bool paused)
{
    if (game) {
        game->state.paused = paused;
    }
}

void app_game_set_pointer(app_game_handle_t game, int32_t x, int32_t y, bool pressed)
{
    if (!game) {
        return;
    }
    game->state.pointer_x = x < 0 ? 0 : (x >= game->config.width ? game->config.width - 1 : x);
    game->state.pointer_y = y < 0 ? 0 : (y >= game->config.height ? game->config.height - 1 : y);
    game->state.pointer_down = pressed;
    if (pressed && !game->was_down && !game->state.paused) {
        const float gx = ((float)game->state.pointer_x + 0.5f) * APP_GAME_GRID
                         / (float)game->config.width - 0.5f;
        const float gy = ((float)game->state.pointer_y + 0.5f) * APP_GAME_GRID
                         / (float)game->config.height - 0.5f;
        launch_rocket(game, gx, gy);
    }
    game->was_down = pressed;
}

void app_game_update(app_game_handle_t game)
{
    if (!game || game->state.paused) {
        return;
    }
    ++game->state.tick;
    for (int i = 0; i < CELLS; ++i) {
        game->light[i].r *= FIELD_DECAY;
        game->light[i].g *= FIELD_DECAY;
        game->light[i].b *= FIELD_DECAY;
    }
    if ((int32_t)(game->state.tick - game->next_launch) >= 0) {
        if (rocket_count(game) < MAX_AUTO_ROCKETS) {
            const float margin = 8.0f;
            launch_rocket(game, rng_range(game, margin, APP_GAME_GRID - margin),
                          rng_range(game, 9.0f, 19.0f));
        }
        schedule_launch(game);
    }
    step_particles(game);
    game->state.particles = game->count;
}

app_game_snapshot_t app_game_read(app_game_handle_t game)
{
    return game ? game->state : (app_game_snapshot_t) {
        0
    };
}

const app_game_light_t *app_game_light(app_game_handle_t game)
{
    return game ? game->light : NULL;
}
