// SPDX-License-Identifier: Apache-2.0
/* Skylight aquarium: a blue room under a pool. Light falls through an opening
 * in the ceiling, fish school inside the beams, and the floor and one side
 * wall carry moving caustics. Static room shading is baked once at startup;
 * each frame only the dynamic layers are composited at full resolution.
 *
 * View space: camera at the origin looking +z, x right, y down. */
#include "private/aquarium.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Rendered at half the screen size and doubled in the blit: the board's CPU
 * cannot shade 480x480 pixels per frame at a smooth rate. */
#define RES (AQ_RES / 2)
#define NPIX (RES * RES)
#define SCALE ((float)RES / 240.0f)
#define FOCAL (150.0f * SCALE)
#define CEN_X (120.0f * SCALE)
#define CEN_Y (146.0f * SCALE)

#define ROOM_X 1.0f
#define CEIL_Y (-1.0f)
#define FLOOR_Y 0.75f
#define BACK_Z 2.45f
#define SKY_X 0.62f
#define SKY_Z0 1.25f
#define SKY_Z1 1.95f
#define WATER_Y (-1.1f)  /* pool water seen through the opening */
#define POOL_Y (-1.3f)   /* depth where the upper fish swim */
#define LIGHT_DZ (-0.12f) /* light leans toward the camera by this per unit y */
#define MIRROR_Z 1.65f   /* back view mirrors the tank about this depth */
#define ROOM_H (FLOOR_Y - CEIL_Y)

#define FISH_COUNT 15
#define POOL_FISH_COUNT 3
#define FOOD_MAX 36
#define FOOD_PER_DROP 8
#define RIPPLE_MAX 4
#define RIPPLE_LIFE 54
#define FIX 1024.0f

enum { K_ROOM, K_WATER, K_SHAFT, K_FLOOR_LIT };
enum { S_BACK, S_LEFT, S_RIGHT, S_CEIL, S_FLOOR };

typedef struct {
    uint32_t idx;
    int16_t u;
    int16_t v;
    uint8_t w;
    uint8_t pad[3];
} px_t;

typedef struct {
    float x, y, z, vx, vy, vz;
    float tx, ty, tz, ox, oy, oz;
    float base, size, phase;
    uint16_t retarget;
    uint8_t color;
} fish_t;

typedef struct {
    float x, z, vx, vz, tx, tz;
    float base, size, phase;
    uint16_t retarget;
    uint8_t color;
} pool_fish_t;

typedef struct {
    float x, y, z, sway;
    uint16_t age;
    bool active;
} food_t;

typedef struct {
    float u, v;
    uint16_t age;
    bool active;
} ripple_t;

struct aquarium {
    uint32_t rng;
    uint32_t tick;
    bool back_view;
    bool touch;
    float touch_x, touch_y, touch_z; /* world space */
    uint16_t flash;                  /* beam brightening after a drop */
    uint8_t *bg;
    uint8_t *frame;
    uint8_t *kind;
    px_t *water, *floor, *wall[2], *beam;
    int n_water, n_floor, n_wall[2], n_beam;
    uint8_t caustic[128 * 128];
    uint8_t streak[256];
    fish_t fish[FISH_COUNT];
    pool_fish_t pool[POOL_FISH_COUNT];
    food_t food[FOOD_MAX];
    ripple_t ripple[RIPPLE_MAX];
    uint8_t order[FISH_COUNT];
    float order_z[FISH_COUNT];
};

/* ---------------------------------------------------------------- helpers */

static float s_sin[1024];

static void init_sin(void)
{
    for (int i = 0; i < 1024; ++i) {
        s_sin[i] = sinf((float)i * (6.2831853f / 1024.0f));
    }
}

static inline float lsin(float x)
{
    return s_sin[(int)(x * (1024.0f / 6.2831853f)) & 1023];
}

static uint32_t rnd(aquarium_t *a)
{
    uint32_t x = a->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return a->rng = x;
}

static float frand(aquarium_t *a, float lo, float hi)
{
    return lo + (hi - lo) * (float)(rnd(a) >> 8) * (1.0f / 16777216.0f);
}

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smooth01(float t)
{
    t = clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* 1 inside [lo, hi], fading to 0 over `soft` beyond each edge. */
static inline float soft_range(float v, float lo, float hi, float soft)
{
    return smooth01((v - lo) / soft + 0.5f) * smooth01((hi - v) / soft + 0.5f);
}

/* Membership of a view-space point in the slanted column of light. */
static inline float light_column(float x, float y, float z, float soft)
{
    const float cz = z - LIGHT_DZ * (y - CEIL_Y);
    return soft_range(x, -SKY_X, SKY_X, soft) * soft_range(cz, SKY_Z0, SKY_Z1, soft);
}

static inline void world_to_view(const aquarium_t *a, float *x, float *z)
{
    if (a->back_view) {
        *x = -*x;
        *z = 2.0f * MIRROR_Z - *z;
    }
}

static inline uint8_t to_u8(float v)
{
    return (uint8_t)(v <= 0.0f ? 0 : (v >= 1.0f ? 255 : v * 255.0f + 0.5f));
}

static inline void put_rgb(uint8_t *p, float r, float g, float b)
{
    p[0] = to_u8(r);
    p[1] = to_u8(g);
    p[2] = to_u8(b);
}

static inline void add_rgb(uint8_t *p, int r, int g, int b)
{
    r += p[0];
    g += p[1];
    b += p[2];
    p[0] = (uint8_t)(r > 255 ? 255 : r);
    p[1] = (uint8_t)(g > 255 ? 255 : g);
    p[2] = (uint8_t)(b > 255 ? 255 : b);
}

/* Bilinear sample of the tiling caustic texture (coordinates in texels). */
static inline float tex(const aquarium_t *a, float u, float v)
{
    const float fu = floorf(u), fv = floorf(v);
    const int iu = (int)fu, iv = (int)fv;
    const float du = u - fu, dv = v - fv;
    const uint8_t *row0 = a->caustic + (iv & 127) * 128;
    const uint8_t *row1 = a->caustic + ((iv + 1) & 127) * 128;
    const int u0 = iu & 127, u1 = (iu + 1) & 127;
    const float top = row0[u0] + (row0[u1] - row0[u0]) * du;
    const float bot = row1[u0] + (row1[u1] - row1[u0]) * du;
    return top + (bot - top) * dv;
}

/* ------------------------------------------------------------- textures */

static void build_caustic(aquarium_t *a)
{
    enum { CELLS = 44, SIZE = 128 };
    float cx[CELLS], cy[CELLS];
    for (int i = 0; i < CELLS; ++i) {
        cx[i] = frand(a, 0.0f, (float)SIZE);
        cy[i] = frand(a, 0.0f, (float)SIZE);
    }
    for (int y = 0; y < SIZE; ++y) {
        for (int x = 0; x < SIZE; ++x) {
            float f1 = 1e9f, f2 = 1e9f;
            for (int i = 0; i < CELLS; ++i) {
                for (int oy = -1; oy <= 1; ++oy) {
                    for (int ox = -1; ox <= 1; ++ox) {
                        const float dx = (float)x + 0.5f - (cx[i] + (float)SIZE * ox);
                        const float dy = (float)y + 0.5f - (cy[i] + (float)SIZE * oy);
                        const float d = dx * dx + dy * dy;
                        if (d < f1) {
                            f2 = f1;
                            f1 = d;
                        } else if (d < f2) {
                            f2 = d;
                        }
                    }
                }
            }
            float c = 1.0f - (sqrtf(f2) - sqrtf(f1)) / 4.0f;
            c = clampf(c, 0.0f, 1.0f);
            a->caustic[y * SIZE + x] = to_u8(c * c);
        }
    }
}

static void build_streak(aquarium_t *a)
{
    static const int k[5] = {3, 5, 9, 14, 23};
    float ph[5], amp[5];
    for (int i = 0; i < 5; ++i) {
        ph[i] = frand(a, 0.0f, 6.2831853f);
        amp[i] = frand(a, 0.6f, 1.0f) / (1.0f + 0.25f * i);
    }
    float lo = 1e9f, hi = -1e9f, v[256];
    for (int x = 0; x < 256; ++x) {
        v[x] = 0.0f;
        for (int i = 0; i < 5; ++i) {
            v[x] += amp[i] * sinf(ph[i] + (float)(k[i] * x) * (6.2831853f / 256.0f));
        }
        lo = fminf(lo, v[x]);
        hi = fmaxf(hi, v[x]);
    }
    for (int x = 0; x < 256; ++x) {
        const float n = (v[x] - lo) / (hi - lo);
        a->streak[x] = to_u8(n * n);
    }
}

/* ---------------------------------------------------------- static scene */

typedef struct {
    int surf;
    int kind;
    float t;
    float x, y, z;
    float u, v, w; /* dynamic-layer coordinates and weight */
    int wall;      /* 0 left / 1 right caustic patch, -1 none */
} hit_t;

static void classify(int px, int py, hit_t *h)
{
    const float dx = ((float)px + 0.5f - CEN_X) / FOCAL;
    const float dy = ((float)py + 0.5f - CEN_Y) / FOCAL;
    float t = BACK_Z;
    int surf = S_BACK;
    if (dx < -1e-5f && -ROOM_X / dx < t) {
        t = -ROOM_X / dx;
        surf = S_LEFT;
    } else if (dx > 1e-5f && ROOM_X / dx < t) {
        t = ROOM_X / dx;
        surf = S_RIGHT;
    }
    if (dy < -1e-5f && CEIL_Y / dy < t) {
        t = CEIL_Y / dy;
        surf = S_CEIL;
    } else if (dy > 1e-5f && FLOOR_Y / dy < t) {
        t = FLOOR_Y / dy;
        surf = S_FLOOR;
    }
    h->surf = surf;
    h->t = t;
    h->x = dx * t;
    h->y = dy * t;
    h->z = t;
    h->kind = K_ROOM;
    h->wall = -1;
    h->u = h->v = h->w = 0.0f;

    if (surf == S_CEIL && fabsf(h->x) < SKY_X && h->z > SKY_Z0 && h->z < SKY_Z1) {
        const float t2 = WATER_Y / dy;
        const float wx = dx * t2;
        if (fabsf(wx) < SKY_X && t2 > SKY_Z0 && t2 < SKY_Z1) {
            h->kind = K_WATER;
            h->u = wx;
            h->v = t2;
        } else {
            h->kind = K_SHAFT;
        }
    } else if (surf == S_FLOOR) {
        const float w = light_column(h->x, FLOOR_Y, h->z, 0.09f);
        if (w > 0.02f) {
            h->kind = K_FLOOR_LIT;
            h->u = h->x;
            h->v = h->z;
            h->w = w;
        }
    } else if (surf == S_LEFT || surf == S_RIGHT) {
        const float w = soft_range(h->y, -0.62f, 0.6f, 0.3f) * soft_range(h->z, 0.95f, 1.95f, 0.3f);
        if (w > 0.02f) {
            h->wall = surf == S_LEFT ? 0 : 1;
            h->u = h->z;
            h->v = h->y;
            h->w = w;
        }
    }
}

static void shade_room(const hit_t *h, int px, int py, uint8_t *out)
{
    static const float albedo[5][3] = {
        {0.20f, 0.50f, 0.86f}, /* back */
        {0.17f, 0.45f, 0.82f}, /* left */
        {0.17f, 0.45f, 0.82f}, /* right */
        {0.13f, 0.37f, 0.74f}, /* ceiling */
        {0.22f, 0.52f, 0.88f}, /* floor */
    };
    static const float face[5] = {1.0f, 0.86f, 0.86f, 0.78f, 1.0f};
    float edge;
    switch (h->surf) {
    case S_LEFT:
    case S_RIGHT:
        edge = fminf(fminf(h->y - CEIL_Y, FLOOR_Y - h->y), BACK_Z - h->z);
        break;
    case S_CEIL:
    case S_FLOOR:
        edge = fminf(ROOM_X - fabsf(h->x), BACK_Z - h->z);
        break;
    default:
        edge = fminf(ROOM_X - fabsf(h->x), fminf(h->y - CEIL_Y, FLOOR_Y - h->y));
        break;
    }
    const float ao = 1.0f - 0.32f * expf(-fmaxf(edge, 0.0f) / 0.11f);

    const float cz = h->z - LIGHT_DZ * (h->y - CEIL_Y);
    const float ex = fmaxf(0.0f, fabsf(h->x) - SKY_X);
    const float ez = fmaxf(0.0f, fmaxf(SKY_Z0 - cz, cz - SKY_Z1));
    const float glow = 0.55f * expf(-sqrtf(ex * ex + ez * ez) * 2.2f);

    const float nx = ((float)px + 0.5f - 120.0f * SCALE) / (120.0f * SCALE);
    const float ny = ((float)py + 0.5f - 126.0f * SCALE) / (120.0f * SCALE);
    const float vig = clampf((1.3f - sqrtf(nx * nx + ny * ny)) / 0.6f, 0.2f, 1.0f);

    const float l = (0.34f + glow) * ao * face[h->surf] * vig;
    float r = albedo[h->surf][0] * l, g = albedo[h->surf][1] * l, b = albedo[h->surf][2] * l;
    if (h->kind == K_SHAFT) {
        /* Inner sides of the opening, lit by the water above. */
        r = 0.50f;
        g = 0.78f;
        b = 0.98f;
    } else if (h->kind == K_WATER) {
        r = 0.4f;
        g = 0.8f;
        b = 1.0f;
    }
    put_rgb(out, r, g, b);
}

/* Integrates the slanted light column along every view ray. */
static void march_beams(int px, int py, float t_hit, float *out_density, float *out_x)
{
    const float dx = ((float)px + 0.5f - CEN_X) / FOCAL;
    const float dy = ((float)py + 0.5f - CEN_Y) / FOCAL;
    const float t0 = 0.8f;
    if (t_hit <= t0) {
        *out_density = 0.0f;
        return;
    }
    enum { STEPS = 28 };
    const float dt = (t_hit - t0) / STEPS;
    float acc = 0.0f, ax = 0.0f;
    for (int i = 0; i < STEPS; ++i) {
        const float t = t0 + ((float)i + 0.5f) * dt;
        const float x = dx * t, y = dy * t;
        const float w = light_column(x, y, t, 0.1f);
        if (w <= 0.0f) {
            continue;
        }
        const float fall = 1.0f - 0.55f * (y - CEIL_Y) / ROOM_H;
        acc += w * fall * dt;
        ax += w * fall * dt * x;
    }
    *out_density = acc;
    *out_x = acc > 0.0f ? ax / acc : 0.0f;
}

static px_t make_px(int idx, float u, float v, float w)
{
    px_t p = {(uint32_t)idx, (int16_t)(u * FIX), (int16_t)(v * FIX), to_u8(w), {0}};
    return p;
}

static bool build_scene(aquarium_t *a)
{
    int counts[5] = {0};
    for (int py = 0; py < RES; ++py) {
        for (int px = 0; px < RES; ++px) {
            hit_t h;
            classify(px, py, &h);
            const int idx = py * RES + px;
            a->kind[idx] = (uint8_t)h.kind;
            shade_room(&h, px, py, a->bg + idx * 3);
            if (h.kind == K_WATER) {
                counts[0]++;
            } else if (h.kind == K_FLOOR_LIT) {
                counts[1]++;
            }
            if (h.wall >= 0) {
                counts[2 + h.wall]++;
            }
            float density, bx = 0.0f;
            march_beams(px, py, h.t, &density, &bx);
            if (density * 330.0f >= 3.0f) {
                counts[4]++;
            }
        }
    }
    a->water = malloc(sizeof(px_t) * (counts[0] + 1));
    a->floor = malloc(sizeof(px_t) * (counts[1] + 1));
    a->wall[0] = malloc(sizeof(px_t) * (counts[2] + 1));
    a->wall[1] = malloc(sizeof(px_t) * (counts[3] + 1));
    a->beam = malloc(sizeof(px_t) * (counts[4] + 1));
    if (!a->water || !a->floor || !a->wall[0] || !a->wall[1] || !a->beam) {
        return false;
    }
    for (int py = 0; py < RES; ++py) {
        for (int px = 0; px < RES; ++px) {
            hit_t h;
            classify(px, py, &h);
            const int idx = py * RES + px;
            if (h.kind == K_WATER) {
                a->water[a->n_water++] = make_px(idx, h.u, h.v, 1.0f);
            } else if (h.kind == K_FLOOR_LIT) {
                a->floor[a->n_floor++] = make_px(idx, h.u, h.v, h.w);
            }
            if (h.wall >= 0) {
                a->wall[h.wall][a->n_wall[h.wall]++] = make_px(idx, h.u, h.v, h.w);
            }
            float density, bx = 0.0f;
            march_beams(px, py, h.t, &density, &bx);
            const float level = density * 330.0f;
            if (level >= 3.0f) {
                px_t p = {(uint32_t)idx, (int16_t)((bx + SKY_X) / (2.0f * SKY_X) * 255.0f), 0,
                          (uint8_t)(level > 255.0f ? 255 : level), {0}};
                a->beam[a->n_beam++] = p;
            }
        }
    }
    return true;
}

/* ------------------------------------------------------------------ fish */

static const float PALETTE[8][3] = {
    {1.00f, 0.42f, 0.10f}, /* orange */
    {1.00f, 0.70f, 0.16f}, /* gold */
    {0.96f, 0.97f, 1.00f}, /* white */
    {0.92f, 0.22f, 0.12f}, /* red */
    {0.20f, 0.74f, 0.70f}, /* teal */
    {1.00f, 0.56f, 0.64f}, /* pink */
    {1.00f, 0.86f, 0.32f}, /* yellow */
    {0.56f, 0.68f, 0.84f}, /* slate */
};

static uint8_t pick_color(aquarium_t *a, bool pool)
{
    /* Room fish follow the reference mix; pool fish are mostly warm. */
    static const uint8_t room_mix[16] = {0, 0, 0, 0, 0, 1, 1, 1, 3, 3, 3, 6, 2, 4, 7, 5};
    static const uint8_t pool_mix[8] = {0, 0, 0, 1, 1, 3, 6, 2};
    return pool ? pool_mix[rnd(a) & 7] : room_mix[rnd(a) & 15];
}

static void fish_target(aquarium_t *a, fish_t *f)
{
    const bool beam = (rnd(a) & 1) != 0;
    f->tx = beam ? frand(a, -0.45f, 0.45f) : frand(a, -0.8f, 0.8f);
    f->ty = frand(a, -0.82f, 0.45f);
    f->tz = beam ? frand(a, 1.3f, 2.0f) : frand(a, 1.25f, 2.1f);
    f->retarget = (uint16_t)(80 + (rnd(a) % 180));
}

static void pool_target(aquarium_t *a, pool_fish_t *f)
{
    f->tx = frand(a, -0.95f, 0.95f);
    f->tz = frand(a, 1.0f, 2.2f);
    f->retarget = (uint16_t)(90 + (rnd(a) % 200));
}

static void init_fish(aquarium_t *a)
{
    for (int i = 0; i < FISH_COUNT; ++i) {
        fish_t *f = &a->fish[i];
        memset(f, 0, sizeof(*f));
        f->x = frand(a, -0.6f, 0.6f);
        f->y = frand(a, -0.8f, 0.4f);
        f->z = frand(a, 1.15f, 2.15f);
        f->base = frand(a, 0.0055f, 0.0095f);
        f->size = (rnd(a) % 5 == 0) ? frand(a, 0.3f, 0.36f) : frand(a, 0.22f, 0.29f);
        f->phase = frand(a, 0.0f, 6.28f);
        const float ang = frand(a, 0.0f, 6.28f);
        f->vx = cosf(ang) * f->base;
        f->vz = sinf(ang) * f->base * 0.5f;
        f->ox = frand(a, -0.2f, 0.2f);
        f->oy = frand(a, -0.16f, 0.16f);
        f->oz = frand(a, -0.2f, 0.2f);
        f->color = pick_color(a, false);
        fish_target(a, f);
    }
    for (int i = 0; i < POOL_FISH_COUNT; ++i) {
        pool_fish_t *f = &a->pool[i];
        memset(f, 0, sizeof(*f));
        f->x = frand(a, -0.9f, 0.9f);
        f->z = frand(a, 1.05f, 2.15f);
        f->base = frand(a, 0.004f, 0.008f);
        f->size = frand(a, 0.24f, 0.3f);
        f->phase = frand(a, 0.0f, 6.28f);
        f->color = pick_color(a, true);
        pool_target(a, f);
    }
}

static void limit_speed(float *vx, float *vy, float *vz, float lo, float hi)
{
    const float s = sqrtf(*vx * *vx + *vy * *vy + *vz * *vz);
    float k = 1.0f;
    if (s > hi) {
        k = hi / s;
    } else if (s < lo && s > 1e-6f) {
        k = lo / s;
    }
    *vx *= k;
    *vy *= k;
    *vz *= k;
}

static void update_fish(aquarium_t *a)
{
    for (int i = 0; i < FISH_COUNT; ++i) {
        fish_t *f = &a->fish[i];
        float gx = f->tx, gy = f->ty, gz = f->tz;
        float spd = f->base, gain = 0.045f;

        int best = -1;
        float best_d = 1.5f;
        for (int k = 0; k < FOOD_MAX; ++k) {
            const food_t *p = &a->food[k];
            if (!p->active) {
                continue;
            }
            const float dx = p->x - f->x, dy = p->y - f->y, dz = p->z - f->z;
            const float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d < best_d) {
                best_d = d;
                best = k;
            }
        }
        if (best >= 0) {
            food_t *p = &a->food[best];
            if (best_d < 0.055f) {
                p->active = false;
            }
            gx = p->x;
            gy = p->y;
            gz = p->z;
            spd = f->base * 2.6f;
            gain = 0.11f;
        } else if (a->touch) {
            gx = a->touch_x + f->ox;
            gy = a->touch_y + f->oy;
            gz = a->touch_z + f->oz;
            spd = f->base * 2.0f;
            gain = 0.08f;
        } else {
            const float dx = gx - f->x, dy = gy - f->y, dz = gz - f->z;
            if (--f->retarget == 0 || dx * dx + dy * dy + dz * dz < 0.012f) {
                fish_target(a, f);
            }
        }

        float dx = gx - f->x, dy = gy - f->y, dz = gz - f->z;
        const float d = sqrtf(dx * dx + dy * dy + dz * dz);
        float ax = 0.0f, ay = 0.0f, az = 0.0f;
        if (d > 1e-4f) {
            const float arrive = fminf(1.0f, d / 0.12f);
            ax = (dx / d * spd * arrive - f->vx) * gain;
            ay = (dy / d * spd * arrive - f->vy) * gain;
            az = (dz / d * spd * arrive - f->vz) * gain;
        }

        float avx = 0.0f, avy = 0.0f, avz = 0.0f;
        int n = 0;
        for (int j = 0; j < FISH_COUNT; ++j) {
            if (j == i) {
                continue;
            }
            const fish_t *o = &a->fish[j];
            const float ex = f->x - o->x, ey = f->y - o->y, ez = f->z - o->z;
            const float d2 = ex * ex + ey * ey + ez * ez;
            if (d2 < 0.017f && d2 > 1e-8f) {
                const float dd = sqrtf(d2);
                const float push = (0.13f - dd) * 0.03f / dd;
                ax += ex * push;
                ay += ey * push;
                az += ez * push;
            }
            if (d2 < 0.07f) {
                avx += o->vx;
                avy += o->vy;
                avz += o->vz;
                n++;
            }
        }
        if (n && best < 0) {
            ax += (avx / n - f->vx) * 0.025f;
            ay += (avy / n - f->vy) * 0.025f;
            az += (avz / n - f->vz) * 0.025f;
        }

        if (f->x > 0.88f) ax -= (f->x - 0.88f) * 0.04f;
        if (f->x < -0.88f) ax -= (f->x + 0.88f) * 0.04f;
        if (f->y < -0.9f) ay -= (f->y + 0.9f) * 0.04f;
        if (f->y > 0.6f) ay -= (f->y - 0.6f) * 0.04f;
        if (f->z < 1.2f) az -= (f->z - 1.2f) * 0.04f;
        if (f->z > 2.22f) az -= (f->z - 2.22f) * 0.04f;

        f->vx += ax;
        f->vy = (f->vy + ay) * 0.96f;
        f->vz += az;
        /* Keep fish mostly side-on to the viewer like the reference school. */
        const float side = fabsf(f->vx);
        const float vz_max = fmaxf(side * 0.7f, spd * 0.3f);
        const float vy_max = fmaxf(side * 0.4f, spd * 0.25f);
        f->vz = clampf(f->vz, -vz_max, vz_max);
        f->vy = clampf(f->vy, -vy_max, vy_max);
        limit_speed(&f->vx, &f->vy, &f->vz, f->base * 0.35f, spd * 1.25f);
        f->x += f->vx;
        f->y += f->vy;
        f->z += f->vz;
        const float s = sqrtf(f->vx * f->vx + f->vy * f->vy + f->vz * f->vz);
        f->phase += 0.16f + s * 30.0f;
    }

    for (int i = 0; i < POOL_FISH_COUNT; ++i) {
        pool_fish_t *f = &a->pool[i];
        float gx = f->tx, gz = f->tz, spd = f->base, gain = 0.04f;
        const ripple_t *best = NULL;
        float best_d = 0.8f;
        for (int k = 0; k < RIPPLE_MAX; ++k) {
            const ripple_t *r = &a->ripple[k];
            if (!r->active || r->age > 45) {
                continue;
            }
            const float d = hypotf(r->u - f->x, r->v - f->z);
            if (d < best_d) {
                best_d = d;
                best = r;
            }
        }
        if (best) {
            gx = best->u;
            gz = best->v;
            spd = f->base * 2.4f;
            gain = 0.1f;
        } else {
            const float dx = gx - f->x, dz = gz - f->z;
            if (--f->retarget == 0 || dx * dx + dz * dz < 0.01f) {
                pool_target(a, f);
            }
        }
        const float dx = gx - f->x, dz = gz - f->z;
        const float d = sqrtf(dx * dx + dz * dz);
        if (d > 1e-4f) {
            const float arrive = fminf(1.0f, d / 0.1f);
            f->vx += (dx / d * spd * arrive - f->vx) * gain;
            f->vz += (dz / d * spd * arrive - f->vz) * gain;
        }
        for (int j = 0; j < POOL_FISH_COUNT; ++j) {
            const pool_fish_t *o = &a->pool[j];
            const float ex = f->x - o->x, ez = f->z - o->z;
            const float d2 = ex * ex + ez * ez;
            if (j != i && d2 < 0.012f && d2 > 1e-8f) {
                const float dd = sqrtf(d2);
                const float push = (0.11f - dd) * 0.03f / dd;
                f->vx += ex * push;
                f->vz += ez * push;
            }
        }
        float vy = 0.0f;
        limit_speed(&f->vx, &vy, &f->vz, f->base * 0.3f, spd * 1.25f);
        f->x += f->vx;
        f->z += f->vz;
        const float s = hypotf(f->vx, f->vz);
        f->phase += 0.14f + s * 30.0f;
    }
}

static void update_food(aquarium_t *a)
{
    for (int k = 0; k < FOOD_MAX; ++k) {
        food_t *p = &a->food[k];
        if (!p->active) {
            continue;
        }
        p->age++;
        if (p->y < FLOOR_Y - 0.03f) {
            p->y += p->y < -0.95f ? 0.006f : 0.0036f;
            p->x += 0.0014f * lsin(p->sway + p->age * 0.11f);
        }
        if (p->age > 720) {
            p->active = false;
        }
    }
    for (int k = 0; k < RIPPLE_MAX; ++k) {
        ripple_t *r = &a->ripple[k];
        if (r->active && ++r->age > RIPPLE_LIFE) {
            r->active = false;
        }
    }
    if (a->flash) {
        a->flash--;
    }
}

/* ------------------------------------------------------------ rendering */

typedef struct {
    float r, g, b;
} rgb_t;

static inline void blend_rgb(uint8_t *p, float r, float g, float b, float alpha)
{
    const float keep = (1.0f - alpha) * (1.0f / 255.0f);
    put_rgb(p, p[0] * keep + r * alpha, p[1] * keep + g * alpha, p[2] * keep + b * alpha);
}

/* Draws one slender fish between projected head and tail points. `width`
 * is the on-screen body height in pixels. The body is a spindle with a thin
 * tail stalk, a large forked tail and translucent dorsal / belly fins. It is
 * darker along the back, paler on the belly, with a soft highlight stripe;
 * edges are anti-aliased by approximate signed distance. */
static void draw_fish(aquarium_t *a, float hx, float hy, float tx, float ty, float width,
                      float phase, rgb_t c, int mask)
{
    float ax = hx - tx, ay = hy - ty;
    float len = sqrtf(ax * ax + ay * ay);
    float dx = 1.0f, dy = 0.0f;
    if (len > 1e-3f) {
        dx = ax / len;
        dy = ay / len;
    }
    if (width < 1.2f) {
        width = 1.2f;
    }
    len = fmaxf(len, width * 2.2f);
    const float cx = (hx + tx) * 0.5f, cy = (hy + ty) * 0.5f;
    const float rad = fmaxf(len * 0.56f, width * 1.1f) + 2.0f;
    const int x0 = (int)fmaxf(0.0f, floorf(cx - rad)), x1 = (int)fminf(RES - 1.0f, ceilf(cx + rad));
    const int y0 = (int)fmaxf(0.0f, floorf(cy - rad)), y1 = (int)fminf(RES - 1.0f, ceilf(cy + rad));
    const float inv_len = 1.0f / len, inv_w = 1.0f / width;
    /* Which side of the body axis faces screen-up. */
    const float up = dx >= 0.0f ? -1.0f : 1.0f;
    const bool eye = width >= 3.0f;
    const float eye_r = fmaxf(0.55f, width * 0.11f);
    /* Fins are paler and partly see-through. */
    const rgb_t fin = {c.r * 0.8f + 0.2f, c.g * 0.8f + 0.16f, c.b * 0.8f + 0.12f};
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const int idx = y * RES + x;
            if (mask >= 0 && a->kind[idx] != mask) {
                continue;
            }
            const float px = (float)x + 0.5f - cx, py = (float)y + 0.5f - cy;
            const float an = (px * dx + py * dy) * inv_len;
            if (an < -0.52f || an > 0.52f) {
                continue;
            }
            float bn = (-px * dy + py * dx) * inv_w;
            /* Swim wave: grows toward the tail. */
            bn -= 0.22f * lsin(phase - an * 6.0f) * (0.5f - an) * (0.5f - an);
            const float sb = bn * up; /* + toward the back */
            const float abn = fabsf(bn);

            /* Body half-height along the axis (body spans an -0.24..0.5). */
            float h = 0.0f;
            if (an > -0.26f) {
                float u = (an + 0.24f) * (1.0f / 0.74f);
                u = clampf(u, 0.0f, 1.0f);
                u = u * (1.3f - 0.3f * u); /* fullest just ahead of the middle */
                h = 0.5f * lsin(3.14159f * u);
                h = fmaxf(h, 0.08f);
                if (an > 0.49f) {
                    h = 0.0f;
                }
            }
            float body_a = 0.0f;
            if (h > 0.0f) {
                body_a = clampf((h - abn) * width + 0.5f, 0.0f, 1.0f);
                body_a *= clampf((0.5f - an) * len + 0.5f, 0.0f, 1.0f);
            }

            /* Forked tail fan. */
            float fin_a = 0.0f;
            if (an < -0.17f) {
                const float t = (-0.17f - an) * (1.0f / 0.33f);
                const float thw = 0.08f + 0.62f * t;
                float ta = clampf((thw - abn) * width + 0.5f, 0.0f, 1.0f);
                ta *= clampf((an + 0.5f) * len + 0.5f, 0.0f, 1.0f);
                if (t > 0.4f) {
                    ta *= clampf((abn - (t - 0.4f) * 0.95f) * width + 0.5f, 0.0f, 1.0f);
                }
                fin_a = fmaxf(fin_a, ta * (0.92f - 0.3f * t));
            }
            /* Dorsal fin on the back, belly fins underneath. */
            if (an > -0.14f && an < 0.24f && sb > 0.0f) {
                const float f = 0.2f * lsin(3.14159f * (an + 0.14f) * (1.0f / 0.38f)) * (0.6f + (0.24f - an));
                fin_a = fmaxf(fin_a, clampf((h + f - sb) * width + 0.5f, 0.0f, 1.0f) * 0.7f);
            }
            if (an > -0.16f && an < 0.18f && sb < 0.0f) {
                const float fa = an < 0.02f ? (an + 0.16f) * (1.0f / 0.18f) : (0.18f - an) * (1.0f / 0.16f);
                const float f = 0.12f * fa;
                fin_a = fmaxf(fin_a, clampf((h + f + sb) * width + 0.5f, 0.0f, 1.0f) * 0.6f);
            }

            const float alpha = fmaxf(body_a, fin_a);
            if (alpha <= 0.0f) {
                continue;
            }
            float r, g, b;
            if (body_a >= fin_a) {
                const float across = clampf(sb / fmaxf(h, 0.08f), -1.0f, 1.0f);
                /* Darker back, pale belly, highlight stripe above the middle. */
                const float k = 0.78f + 0.12f * (1.0f - across) * 0.5f + 0.18f * fmaxf(0.0f, 0.5f - fabsf(across - 0.25f) * 2.0f);
                const float belly = 0.45f * fmaxf(0.0f, -across - 0.2f);
                r = c.r * k * (1.0f - belly) + 1.0f * belly;
                g = c.g * k * (1.0f - belly) + 0.95f * belly;
                b = c.b * k * (1.0f - belly) + 0.86f * belly;
                if (across > 0.55f) {
                    const float d = 1.0f - 0.25f * (across - 0.55f);
                    r *= d;
                    g *= d;
                    b *= d;
                }
                /* Gill line. */
                const float gl = 1.0f - 0.25f * clampf(1.0f - fabsf(an - 0.3f) * len * 0.9f, 0.0f, 1.0f);
                r *= gl;
                g *= gl;
                b *= gl;
            } else {
                /* Fins: faint rays along their length. */
                const float ray = 0.88f + 0.12f * lsin(bn * 38.0f);
                r = fin.r * ray;
                g = fin.g * ray;
                b = fin.b * ray;
            }
            if (eye && body_a > 0.0f) {
                const float ea = (an - 0.39f) * len, eb = (sb - 0.1f) * width;
                const float ed = sqrtf(ea * ea + eb * eb);
                const float dark = clampf(eye_r - ed + 0.5f, 0.0f, 1.0f) * 0.9f;
                r *= 1.0f - dark;
                g *= 1.0f - dark;
                b *= 1.0f - dark * 0.8f;
            }
            blend_rgb(a->frame + idx * 3, r, g, b, alpha);
        }
    }
}

static inline bool project(float x, float y, float z, float *sx, float *sy)
{
    if (z < 0.3f) {
        return false;
    }
    *sx = CEN_X + FOCAL * x / z;
    *sy = CEN_Y + FOCAL * y / z;
    return true;
}

static void render_water(aquarium_t *a)
{
    const float t = (float)a->tick;
    const float ph = t * 0.045f;
    for (int i = 0; i < a->n_water; ++i) {
        const px_t *p = &a->water[i];
        const float u = p->u / FIX, v = p->v / FIX;
        const float wu = u * 150.0f + 8.0f * lsin(v * 9.0f + ph);
        const float wv = v * 150.0f + 8.0f * lsin(u * 8.0f - ph * 1.3f);
        const float ca = tex(a, wu + t * 0.7f, wv + 200.0f);
        const float cb = tex(a, wu * 0.8f - t * 0.54f + 300.0f, wv * 0.8f + t * 0.44f + 300.0f);
        float c = (ca + cb) * (1.0f / 510.0f);
        float rip = 0.0f;
        for (int k = 0; k < RIPPLE_MAX; ++k) {
            const ripple_t *r = &a->ripple[k];
            if (!r->active) {
                continue;
            }
            const float radius = 0.02f + r->age * 0.011f;
            const float fade = 1.0f - (float)r->age / RIPPLE_LIFE;
            const float d = hypotf(u - r->u, v - r->v);
            const float ring = fmaxf(0.0f, 1.0f - fabsf(d - radius) / 0.03f)
                               + 0.6f * fmaxf(0.0f, 1.0f - fabsf(d - radius * 0.62f) / 0.025f);
            rip += ring * fade * 0.55f;
            c *= 1.0f - 0.35f * fade * fmaxf(0.0f, 1.0f - d / (radius + 0.05f));
        }
        /* Darken toward the rim of the opening for depth. */
        const float rim = soft_range(u, -SKY_X, SKY_X, 0.18f) * soft_range(v, SKY_Z0, SKY_Z1, 0.18f);
        const float base = 0.72f + 0.28f * rim;
        put_rgb(a->frame + p->idx * 3,
                (0.26f + 0.62f * c) * base + rip,
                (0.66f + 0.32f * c) * base + rip,
                (0.90f + 0.10f * c) * base + rip);
    }
}

static void render_pool_fish(aquarium_t *a)
{
    for (int i = 0; i < POOL_FISH_COUNT; ++i) {
        const pool_fish_t *f = &a->pool[i];
        const float s = fmaxf(hypotf(f->vx, f->vz), 1e-5f);
        const float hx = f->vx / s * f->size * 0.5f, hz = f->vz / s * f->size * 0.5f;
        float sx0, sy0, sx1, sy1;
        if (!project(f->x + hx, POOL_Y, f->z + hz, &sx0, &sy0)
            || !project(f->x - hx, POOL_Y, f->z - hz, &sx1, &sy1)) {
            continue;
        }
        const float *pc = PALETTE[f->color];
        const rgb_t c = {pc[0] * 0.78f + 0.12f, pc[1] * 0.78f + 0.2f, pc[2] * 0.78f + 0.24f};
        draw_fish(a, sx0, sy0, sx1, sy1, f->size * 0.22f * FOCAL / f->z, f->phase, c, K_WATER);
    }
}

static void render_floor(aquarium_t *a)
{
    const float t = (float)a->tick;
    const float ph = t * 0.04f;
    for (int i = 0; i < a->n_floor; ++i) {
        const px_t *p = &a->floor[i];
        const float u = p->u / FIX, v = p->v / FIX;
        const float wu = u * 96.0f + 6.0f * lsin(v * 7.0f + ph);
        const float wv = v * 96.0f + 6.0f * lsin(u * 6.0f - ph * 1.2f);
        const float ca = tex(a, wu + t * 0.6f, wv);
        const float cb = tex(a, wu * 0.85f - t * 0.48f + 100.0f, wv * 0.85f + t * 0.36f);
        const float c = (ca + cb) * (1.0f / 510.0f);
        const float l = (p->w / 255.0f) * (0.42f + 0.95f * c);
        add_rgb(a->frame + p->idx * 3, (int)(150.0f * l), (int)(185.0f * l), (int)(200.0f * l));
    }
}

static void render_wall(aquarium_t *a)
{
    const int side = a->back_view ? 1 : 0;
    const int t = (int)a->tick;
    for (int i = 0; i < a->n_wall[side]; ++i) {
        const px_t *p = &a->wall[side][i];
        const float u = p->u / FIX, v = p->v / FIX;
        const float stripe = a->streak[((int)(u * 340.0f) + t / 2) & 255] * (1.0f / 255.0f);
        const float mod = 0.45f + 0.55f * a->streak[((int)(v * 70.0f) - t / 3 + 90) & 255] * (1.0f / 255.0f);
        const float l = (p->w / 255.0f) * stripe * mod;
        add_rgb(a->frame + p->idx * 3, (int)(120.0f * l), (int)(165.0f * l), (int)(210.0f * l));
    }
}

static void render_shadows(aquarium_t *a)
{
    for (int i = 0; i < FISH_COUNT; ++i) {
        const fish_t *f = &a->fish[i];
        float x = f->x, z = f->z, vx = f->vx, vz = f->vz;
        world_to_view(a, &x, &z);
        if (a->back_view) {
            vx = -vx;
            vz = -vz;
        }
        const float drop = FLOOR_Y - f->y;
        const float fx = x, fz = z + LIGHT_DZ * drop;
        float sx, sy;
        if (!project(fx, FLOOR_Y, fz, &sx, &sy) || sy < 0.0f) {
            continue;
        }
        const float hs = fmaxf(hypotf(vx, vz), 1e-5f);
        const float spread = 1.0f + 0.35f * drop;
        const float half_len = f->size * 0.42f * spread;
        float hx = sx, hy = sy;
        project(fx + vx / hs * half_len, FLOOR_Y, fz + vz / hs * half_len, &hx, &hy);
        float ax = hx - sx, ay = hy - sy;
        float len = fmaxf(sqrtf(ax * ax + ay * ay), 1.0f);
        ax /= len;
        ay /= len;
        const float wid = fmaxf(f->size * 0.08f * spread * FOCAL / fz, 0.8f);
        const float strength = 0.5f * (1.0f - 0.45f * drop / ROOM_H);
        const float rad = len + 1.5f;
        for (int y = (int)(sy - rad); y <= (int)(sy + rad); ++y) {
            if (y < 0 || y >= RES) {
                continue;
            }
            for (int xx = (int)(sx - rad); xx <= (int)(sx + rad); ++xx) {
                if (xx < 0 || xx >= RES) {
                    continue;
                }
                const int idx = y * RES + xx;
                if (a->kind[idx] != K_FLOOR_LIT) {
                    continue;
                }
                const float px = (float)xx + 0.5f - sx, py = (float)y + 0.5f - sy;
                const float an = (px * ax + py * ay) / len;
                const float bn = (-px * ay + py * ax) / wid;
                const float q = an * an + bn * bn;
                if (q >= 1.0f) {
                    continue;
                }
                const float k = 1.0f - strength * (1.0f - q);
                uint8_t *c = a->frame + idx * 3;
                c[0] = (uint8_t)(c[0] * k);
                c[1] = (uint8_t)(c[1] * k);
                c[2] = (uint8_t)(c[2] * (0.25f + 0.75f * k));
            }
        }
    }
}

static void render_beams(aquarium_t *a)
{
    const int t = (int)a->tick;
    const float gain = (0.42f + 0.18f * (a->flash / 30.0f)) / 255.0f;
    for (int i = 0; i < a->n_beam; ++i) {
        const px_t *p = &a->beam[i];
        const int u = p->u;
        const float s1 = a->streak[(u + t / 3) & 255];
        const float s2 = a->streak[((u * 3) / 2 + 512 - t / 2) & 255];
        const float k = p->w * gain * (0.3f + 0.7f * (s1 * 0.6f + s2 * 0.4f) * (1.0f / 255.0f));
        add_rgb(a->frame + p->idx * 3, (int)(170.0f * k), (int)(215.0f * k), (int)(240.0f * k));
    }
}

static void render_food(aquarium_t *a)
{
    for (int k = 0; k < FOOD_MAX; ++k) {
        const food_t *p = &a->food[k];
        if (!p->active || p->y < CEIL_Y) {
            continue;
        }
        float x = p->x, z = p->z, sx, sy;
        world_to_view(a, &x, &z);
        if (!project(x, p->y, z, &sx, &sy)) {
            continue;
        }
        const int ix = (int)sx, iy = (int)sy;
        const int size = z < 1.35f ? 4 : (z < 1.8f ? 3 : 2);
        for (int y = iy; y < iy + size; ++y) {
            for (int xx = ix; xx < ix + size; ++xx) {
                if (xx >= 0 && xx < RES && y >= 0 && y < RES) {
                    put_rgb(a->frame + (y * RES + xx) * 3, 1.0f, 0.84f, 0.52f);
                }
            }
        }
    }
}

static void render_room_fish(aquarium_t *a)
{
    int n = 0;
    for (int i = 0; i < FISH_COUNT; ++i) {
        float x = a->fish[i].x, z = a->fish[i].z;
        world_to_view(a, &x, &z);
        int j = n++;
        while (j > 0 && a->order_z[j - 1] < z) {
            a->order[j] = a->order[j - 1];
            a->order_z[j] = a->order_z[j - 1];
            --j;
        }
        a->order[j] = (uint8_t)i;
        a->order_z[j] = z;
    }
    static const rgb_t fog = {0.22f, 0.5f, 0.84f};
    for (int o = 0; o < n; ++o) {
        const fish_t *f = &a->fish[a->order[o]];
        float x = f->x, z = f->z, vx = f->vx, vy = f->vy, vz = f->vz;
        world_to_view(a, &x, &z);
        if (a->back_view) {
            vx = -vx;
            vz = -vz;
        }
        const float s = fmaxf(sqrtf(vx * vx + vy * vy + vz * vz), 1e-5f);
        const float h = f->size * 0.5f / s;
        float hx, hy, tx, ty;
        if (!project(x + vx * h, f->y + vy * h, z + vz * h, &hx, &hy)
            || !project(x - vx * h, f->y - vy * h, z - vz * h, &tx, &ty)) {
            continue;
        }
        const float lit = 0.88f + 0.35f * light_column(x, f->y, z, 0.15f);
        const float fg = clampf((z - 1.1f) / 1.6f, 0.0f, 0.28f);
        const float *pc = PALETTE[f->color];
        const rgb_t c = {
            pc[0] * lit * (1.0f - fg) + fog.r * fg,
            pc[1] * lit * (1.0f - fg) + fog.g * fg,
            pc[2] * lit * (1.0f - fg) + fog.b * fg,
        };
        draw_fish(a, hx, hy, tx, ty, f->size * 0.23f * FOCAL / z, f->phase, c, -1);
    }
}

/* ------------------------------------------------------------ public API */

aquarium_t *aquarium_create(uint32_t seed)
{
    static bool sin_ready;
    if (!sin_ready) {
        init_sin();
        sin_ready = true;
    }
    aquarium_t *a = calloc(1, sizeof(*a));
    if (!a) {
        return NULL;
    }
    a->rng = seed ? seed : 0x9e3779b9U;
    a->bg = malloc(NPIX * 3);
    a->frame = malloc(NPIX * 3);
    a->kind = malloc(NPIX);
    if (!a->bg || !a->frame || !a->kind) {
        aquarium_destroy(a);
        return NULL;
    }
    build_caustic(a);
    build_streak(a);
    if (!build_scene(a)) {
        aquarium_destroy(a);
        return NULL;
    }
    init_fish(a);
    return a;
}

void aquarium_destroy(aquarium_t *a)
{
    if (!a) {
        return;
    }
    free(a->bg);
    free(a->frame);
    free(a->kind);
    free(a->water);
    free(a->floor);
    free(a->wall[0]);
    free(a->wall[1]);
    free(a->beam);
    free(a);
}

void aquarium_update(aquarium_t *a)
{
    if (!a) {
        return;
    }
    a->tick++;
    update_food(a);
    update_fish(a);
}

void aquarium_render(aquarium_t *a)
{
    if (!a) {
        return;
    }
    memcpy(a->frame, a->bg, NPIX * 3);
    render_water(a);
    render_pool_fish(a);
    render_floor(a);
    render_wall(a);
    render_shadows(a);
    render_beams(a);
    render_food(a);
    render_room_fish(a);
}

static inline uint16_t pack565(const uint8_t *c, int d)
{
    int r = c[0] + d, g = c[1] + (d >> 1), b = c[2] + d;
    r = r > 255 ? 255 : r;
    g = g > 255 ? 255 : g;
    b = b > 255 ? 255 : b;
    return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

void aquarium_blit(const aquarium_t *a, uint16_t *fb, size_t stride)
{
    /* 4x4 Bayer offsets (0..7) hide RGB565 banding in the soft gradients. */
    static const uint8_t bayer[4][4] = {{0, 4, 1, 5}, {6, 2, 7, 3}, {1, 5, 0, 4}, {7, 3, 6, 2}};
    if (!a || !fb) {
        return;
    }
    for (int y = 0; y < RES; ++y) {
        const uint8_t *src = a->frame + (size_t)y * RES * 3;
        const uint8_t *d0 = bayer[(2 * y) & 3], *d1 = bayer[(2 * y + 1) & 3];
        uint16_t *row0 = fb + (size_t)(2 * y) * stride, *row1 = row0 + stride;
        for (int x = 0; x < RES; ++x, src += 3) {
            const int X = 2 * x;
            row0[X] = pack565(src, d0[X & 3]);
            row0[X + 1] = pack565(src, d0[(X + 1) & 3]);
            row1[X] = pack565(src, d1[X & 3]);
            row1[X + 1] = pack565(src, d1[(X + 1) & 3]);
        }
    }
}

void aquarium_set_touch(aquarium_t *a, bool active, float sx, float sy)
{
    if (!a) {
        return;
    }
    a->touch = active;
    if (!active) {
        return;
    }
    const float z = 1.6f;
    float x = clampf((sx * RES - CEN_X) / FOCAL * z, -0.85f, 0.85f);
    const float y = clampf((sy * RES - CEN_Y) / FOCAL * z, -0.85f, 0.5f);
    float wz = z;
    world_to_view(a, &x, &wz); /* the mirror is its own inverse */
    a->touch_x = x;
    a->touch_y = y;
    a->touch_z = wz;
}

void aquarium_drop_food(aquarium_t *a, float sx)
{
    if (!a) {
        return;
    }
    const float px = sx * RES;
    for (int n = 0; n < FOOD_PER_DROP; ++n) {
        int slot = -1;
        for (int k = 0; k < FOOD_MAX; ++k) {
            if (!a->food[k].active) {
                slot = k;
                break;
            }
        }
        if (slot < 0) {
            break;
        }
        food_t *p = &a->food[slot];
        float z = frand(a, 1.42f, 1.85f);
        float x = clampf((px - CEN_X) / FOCAL * z + frand(a, -0.06f, 0.06f), -SKY_X + 0.06f, SKY_X - 0.06f);
        p->y = frand(a, -1.12f, -1.0f);
        world_to_view(a, &x, &z);
        p->x = x;
        p->z = z;
        p->sway = frand(a, 0.0f, 6.28f);
        p->age = 0;
        p->active = true;
    }
    int slot = 0;
    for (int k = 0; k < RIPPLE_MAX; ++k) {
        if (!a->ripple[k].active) {
            slot = k;
            break;
        }
        if (a->ripple[k].age > a->ripple[slot].age) {
            slot = k;
        }
    }
    ripple_t *r = &a->ripple[slot];
    r->v = 1.62f;
    r->u = clampf((px - CEN_X) / FOCAL * r->v, -SKY_X + 0.05f, SKY_X - 0.05f);
    r->age = 0;
    r->active = true;
    a->flash = 30;
}

void aquarium_toggle_view(aquarium_t *a)
{
    if (a) {
        a->back_view = !a->back_view;
    }
}

aquarium_stats_t aquarium_stats(const aquarium_t *a)
{
    aquarium_stats_t s = {0};
    if (!a) {
        return s;
    }
    s.tick = a->tick;
    s.fish = FISH_COUNT + POOL_FISH_COUNT;
    for (int k = 0; k < FOOD_MAX; ++k) {
        s.food += a->food[k].active;
    }
    for (int k = 0; k < RIPPLE_MAX; ++k) {
        s.ripples += a->ripple[k].active;
    }
    s.back_view = a->back_view;
    s.touch = a->touch;
    return s;
}
