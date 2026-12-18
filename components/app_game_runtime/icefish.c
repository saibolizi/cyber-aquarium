// SPDX-License-Identifier: Apache-2.0
/* Goldfish on ice: two goldfish swim over a picture of ice cubes in pale
 * blue water. The background and the goldfish are GPT-generated pictures
 * (tools/make_icefish_assets.py, tools/cut_icefish_sprite.py); the fish
 * sprite is bent so its tail sways and tilted with its heading. Fish never
 * flip on screen: they swim out, turn round out of sight and come back.
 * Drawn straight into the RGB565 framebuffer at full resolution. */
#include "private/icefish.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "private/icefish_assets.h"

#define RES IF_RES
#define FISH_N 2
#define BUBBLE_N 40
#define SW ICE_FISH_W
#define SH ICE_FISH_H

typedef struct {
    float x, y;
    float dir;    /* +1 swimming right, -1 left; never flips on screen */
    float speed;  /* current forward speed, eases toward the wanted one */
    float base;   /* cruising speed */
    float vy, ty;
    float scale;
    float phase;
    float fade;   /* overall opacity; the far fish is a little hazier */
    uint16_t retarget;
    uint16_t dash;
    uint16_t away; /* ticks left off screen before swimming back in */
} fish_t;

typedef struct {
    float x, y, r, vy, ph;
} bubble_t;

struct icefish {
    uint8_t *sprite; /* premultiplied RGBA */
    uint32_t rng;
    uint32_t tick;
    fish_t fish[FISH_N];
    bubble_t bubble[BUBBLE_N];
    bool touch;
    float touch_x, touch_y;
};

static float s_sin[1024];

static inline float lsin(float x)
{
    return s_sin[(int)(x * (1024.0f / 6.2831853f)) & 1023];
}

static inline float lcos(float x)
{
    return lsin(x + 1.5707963f);
}

static uint32_t rnd(icefish_t *s)
{
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return s->rng = x;
}

static float frand(icefish_t *s, float lo, float hi)
{
    return lo + (hi - lo) * (float)(rnd(s) >> 8) * (1.0f / 16777216.0f);
}

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ----------------------------------------------------------------- setup */

static inline float fish_margin(const fish_t *f)
{
    return SW * 0.5f * f->scale + 8.0f; /* just past fully hidden */
}

/* The sprite's long tail trails far behind, so visibility is judged by the
 * body, whose centre sits about a fifth of the sprite width ahead of its centre. */
static inline float body_x(const fish_t *f)
{
    return f->x + f->dir * 0.215f * SW * f->scale;
}

static inline float body_to_edge(const fish_t *f)
{
    return f->dir > 0.0f ? RES - body_x(f) : body_x(f);
}

static inline bool body_in_view(const fish_t *f)
{
    const float bx = body_x(f);
    return !f->away && bx > 60.0f && bx < RES - 60.0f;
}

static void fish_target(icefish_t *s, fish_t *f)
{
    const float my = SH * 0.45f * f->scale + 10.0f;
    f->ty = frand(s, my, RES - my);
    f->retarget = (uint16_t)(120 + rnd(s) % 200);
}

/* Swim back in from a side edge, already facing the new way: the turn
 * happened off screen, so the flat picture never has to flip in view. */
static void fish_enter(icefish_t *s, fish_t *f)
{
    if (s->touch) {
        f->dir = s->touch_x > RES * 0.5f ? -1.0f : 1.0f;
        f->y = clampf(s->touch_y + frand(s, -40.0f, 40.0f), 60.0f, RES - 60.0f);
    } else {
        if ((rnd(s) & 3) != 0) {
            f->dir = -f->dir; /* back out of the edge it left by */
        }
        f->y = frand(s, 70.0f, RES - 70.0f);
    }
    f->x = f->dir > 0.0f ? -fish_margin(f) + 2.0f : RES + fish_margin(f) - 2.0f;
    f->vy = 0.0f;
    f->speed = f->base;
    fish_target(s, f);
}

static void reset_bubble(icefish_t *s, bubble_t *b, bool anywhere)
{
    b->x = frand(s, 0.0f, RES);
    b->y = anywhere ? frand(s, 0.0f, RES + 20.0f) : RES + frand(s, 8.0f, 120.0f);
    /* Mostly medium bubbles, a few small specks and a few big ones. */
    const uint32_t kind = rnd(s) % 6;
    b->r = kind == 0 ? frand(s, 1.8f, 2.8f) : kind == 5 ? frand(s, 6.0f, 8.5f) : frand(s, 3.5f, 5.8f);
    b->vy = 0.45f + b->r * 0.14f;
    b->ph = frand(s, 0.0f, 6.28f);
}

icefish_t *icefish_create(uint32_t seed)
{
    static bool sin_ready;
    if (!sin_ready) {
        for (int i = 0; i < 1024; ++i) {
            s_sin[i] = sinf((float)i * (6.2831853f / 1024.0f));
        }
        sin_ready = true;
    }
    icefish_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->rng = seed ? seed : 0x1cef15edU;
    s->sprite = malloc(SW * SH * 4);
    if (!s->sprite) {
        icefish_destroy(s);
        return NULL;
    }
    for (int i = 0; i < SW * SH; ++i) {
        const uint8_t *p = ICE_FISH + i * 4;
        uint8_t *q = s->sprite + i * 4;
        const int a = p[3];
        q[0] = (uint8_t)((p[0] * a + 127) / 255);
        q[1] = (uint8_t)((p[1] * a + 127) / 255);
        q[2] = (uint8_t)((p[2] * a + 127) / 255);
        q[3] = (uint8_t)a;
    }
    for (int i = 0; i < FISH_N; ++i) {
        fish_t *f = &s->fish[i];
        f->scale = i == 0 ? 1.0f : 0.72f;
        f->fade = i == 0 ? 1.0f : 0.88f;
        f->x = i == 0 ? 330.0f : 150.0f;
        f->y = i == 0 ? 120.0f : 330.0f;
        f->dir = i == 0 ? -1.0f : 1.0f;
        f->base = i == 0 ? 1.05f : 1.2f;
        f->speed = f->base;
        f->phase = i * 2.0f;
        fish_target(s, f);
    }
    for (int k = 0; k < BUBBLE_N; ++k) {
        reset_bubble(s, &s->bubble[k], true);
    }
    return s;
}

void icefish_destroy(icefish_t *s)
{
    if (!s) {
        return;
    }
    free(s->sprite);
    free(s);
}

/* ---------------------------------------------------------------- update */

static void update_fish(icefish_t *s)
{
    for (int i = 0; i < FISH_N; ++i) {
        fish_t *f = &s->fish[i];
        if (f->away) {
            /* Never leave the water empty for long. */
            if (s->fish[i ^ 1].away && f->away > 8 && f->away > s->fish[i ^ 1].away) {
                f->away = 8;
            }
            if (--f->away == 0) {
                fish_enter(s, f);
            }
            continue;
        }
        /* Forward speed: a slow, smooth breathing around the cruise speed,
         * faster when following a finger or darting; it never stops. */
        float want = f->base * (0.85f + 0.2f * lsin(s->tick * 0.011f + i * 2.1f));
        if (s->touch) {
            want *= 1.5f;
        }
        if (f->dash) {
            want *= 1.0f + 2.0f * f->dash / 45.0f;
            f->dash--;
        }
        /* Only one fish may be leaving at a time: if the other is gone or
         * going, the one nearer the edge lingers until the other is back. */
        const fish_t *o2 = &s->fish[i ^ 1];
        if (!body_in_view(o2) && body_to_edge(f) < 120.0f
            && (o2->away || body_to_edge(o2) < body_to_edge(f))) {
            want *= 0.3f;
        }
        f->speed += (want - f->speed) * 0.03f;

        /* Up and down: drift toward a slowly changing depth. */
        if (s->touch) {
            f->ty = s->touch_y;
        } else if (f->retarget == 0) {
            fish_target(s, f);
        } else {
            f->retarget--;
        }
        float vy_want = clampf((f->ty - f->y) * 0.012f, -0.45f * f->speed, 0.45f * f->speed);
        const fish_t *o = &s->fish[i ^ 1];
        if (!o->away && fabsf(f->x - o->x) < 170.0f) {
            const float oy = f->y - o->y;
            const float gap = 95.0f * (f->scale + o->scale) * 0.5f;
            if (fabsf(oy) < gap) {
                const float side = oy >= 0.0f ? 1.0f : -1.0f;
                vy_want += side * (gap - fabsf(oy)) / gap * 0.5f * f->speed;
            }
        }
        f->vy += (vy_want - f->vy) * 0.04f;

        f->x += f->dir * f->speed;
        f->y = clampf(f->y + f->vy, 40.0f, RES - 40.0f);
        f->phase += 0.06f + f->speed * 0.06f;
        if (f->phase > 6283.0f) {
            f->phase -= 6283.1853f;
        }
        const float m = fish_margin(f);
        /* Heading for the edge while the other fish is out of sight: call
         * that one back now, so the water is never left empty. */
        fish_t *other = &s->fish[i ^ 1];
        if (other->away > 1 && body_to_edge(f) < 300.0f) {
            other->away = 1;
        }
        if (f->x > RES + m || f->x < -m) {
            /* Turn round out of sight, then come back - at once if the
             * other fish is about to leave too. */
            f->away = (uint16_t)(s->touch || !body_in_view(other) ? 2 : 20 + rnd(s) % 70);
        }
    }
}

void icefish_update(icefish_t *s)
{
    if (!s) {
        return;
    }
    s->tick++;
    update_fish(s);
    for (int k = 0; k < BUBBLE_N; ++k) {
        bubble_t *b = &s->bubble[k];
        b->y -= b->vy;
        b->x += 0.4f * lsin(b->ph + b->y * 0.035f);
        if (b->y < -b->r - 2.0f) {
            reset_bubble(s, b, false);
        }
    }
}

void icefish_set_touch(icefish_t *s, bool active, float sx, float sy)
{
    if (!s) {
        return;
    }
    s->touch = active;
    if (active) {
        s->touch_x = clampf(sx, 0.0f, 1.0f) * RES;
        s->touch_y = clampf(sy, 0.0f, 1.0f) * RES;
    }
}

void icefish_click(icefish_t *s, float sx)
{
    if (!s) {
        return;
    }
    for (int i = 0; i < FISH_N; ++i) {
        s->fish[i].dash = 45;
    }
    const float x = clampf(sx, 0.05f, 0.95f) * RES;
    for (int k = 0; k < BUBBLE_N; k += 2) {
        bubble_t *b = &s->bubble[k];
        b->x = x + frand(s, -30.0f, 30.0f);
        b->y = RES - frand(s, 0.0f, 60.0f);
        b->vy = 1.2f + b->r * 0.25f;
    }
}

/* ------------------------------------------------------------- rendering */

void icefish_render(icefish_t *s)
{
    (void)s; /* everything is drawn straight into the framebuffer */
}

static inline void blend565(uint16_t *d, float r, float g, float b, float keep)
{
    const uint16_t v = *d;
    float dr = (float)((v >> 11) << 3), dg = (float)(((v >> 5) & 63) << 2), db = (float)((v & 31) << 3);
    int R = (int)(r + dr * keep), G = (int)(g + dg * keep), B = (int)(b + db * keep);
    R = R > 255 ? 255 : R;
    G = G > 255 ? 255 : G;
    B = B > 255 ? 255 : B;
    *d = (uint16_t)(((R & 0xf8) << 8) | ((G & 0xfc) << 3) | (B >> 3));
}

/* front=false: bubbles behind the fish; front=true: every third one in front. */
static void draw_bubbles(const icefish_t *s, uint16_t *fb, size_t stride, bool front)
{
    for (int k = 0; k < BUBBLE_N; ++k) {
        if ((k % 3 == 0) != front) {
            continue;
        }
        const bubble_t *b = &s->bubble[k];
        const float rr = b->r;
        const int y0 = (int)(b->y - rr - 1), y1 = (int)(b->y + rr + 1);
        const int x0 = (int)(b->x - rr - 1), x1 = (int)(b->x + rr + 1);
        for (int y = y0; y <= y1; ++y) {
            if (y < 0 || y >= RES) {
                continue;
            }
            for (int x = x0; x <= x1; ++x) {
                if (x < 0 || x >= RES) {
                    continue;
                }
                const float dx = x + 0.5f - b->x, dy = y + 0.5f - b->y;
                const float d = sqrtf(dx * dx + dy * dy);
                if (d > rr + 0.8f) {
                    continue;
                }
                const float rw = 0.8f + rr * 0.08f;
                const float ring = clampf(1.0f - fabsf(d - rr * 0.85f) / rw, 0.0f, 1.0f) * 0.6f;
                const float hx = dx + rr * 0.35f, hy = dy + rr * 0.35f;
                const float hl = clampf(1.0f - sqrtf(hx * hx + hy * hy) / (rr * 0.3f + 0.5f), 0.0f, 1.0f) * 0.85f;
                /* A faint deep-blue edge on the lower right so bubbles stand out
                 * from the bubbles painted into the background. */
                const float sh = clampf(1.0f - fabsf(d - rr) / 0.9f, 0.0f, 1.0f) *
                                 clampf((dx + dy) / (rr + 0.5f), 0.0f, 1.0f) * 0.35f;
                const float a = clampf(ring * 1.35f + hl + 0.13f, 0.0f, 1.0f);
                const float k2 = (1.0f - a) * (1.0f - sh);
                blend565(fb + (size_t)y * stride + x, 255.0f * a + 20.0f * sh * (1.0f - a),
                         255.0f * a + 90.0f * sh * (1.0f - a), 255.0f * a + 160.0f * sh * (1.0f - a), k2);
            }
        }
    }
}

static void draw_fish(const icefish_t *s, const fish_t *f, uint16_t *fb, size_t stride)
{
    if (f->away) {
        return;
    }
    const float dirx = f->dir;
    const float sx = f->scale, sy = f->scale;
    const float tilt = clampf(atan2f(f->vy, f->speed + 0.1f), -0.35f, 0.35f);
    const float hx = dirx * lcos(tilt), hy = lsin(tilt);  /* toward the head */
    const float nx = -hy * dirx, ny = hx * dirx;          /* toward the belly */
    const float inv_sx = 1.0f / sx, inv_sy = 1.0f / sy;
    /* Tight box around the tilted sprite, plus room for the tail sway. */
    const float hw = SW * 0.5f * f->scale, hh = (SH * 0.5f + 11.0f) * f->scale;
    const float ex = fabsf(hx) * hw + fabsf(nx) * hh + 2.0f;
    const float ey = fabsf(hy) * hw + fabsf(ny) * hh + 2.0f;
    const int x0 = (int)fmaxf(0.0f, f->x - ex), x1 = (int)fminf(RES - 1.0f, f->x + ex);
    const int y0 = (int)fmaxf(0.0f, f->y - ey), y1 = (int)fminf(RES - 1.0f, f->y + ey);
    const float ph = f->phase;
    const float fade = f->fade;
    for (int y = y0; y <= y1; ++y) {
        uint16_t *row = fb + (size_t)y * stride;
        const float py = (float)y + 0.5f - f->y;
        for (int x = x0; x <= x1; ++x) {
            const float px = (float)x + 0.5f - f->x;
            const float fw = px * hx + py * hy;
            const float dn = px * nx + py * ny;
            /* Sprite coordinates: head at small u. */
            const float u = SW * 0.5f - fw * inv_sx;
            if (u < 0.0f || u > SW - 1.001f) {
                continue;
            }
            float v = SH * 0.5f + dn * inv_sy;
            /* Tail sway grows toward the tip; the body barely moves. */
            const float w = clampf((u - SW * 0.52f) * (1.0f / (SW * 0.48f)), 0.0f, 1.0f);
            v -= (9.0f * w * w + 0.5f) * lsin(ph - u * 0.04f);
            if (v < 0.0f || v > SH - 1.001f) {
                continue;
            }
            const int iu = (int)u, iv = (int)v;
            const float fu = u - iu, fv = v - iv;
            const uint8_t *p00 = s->sprite + (iv * SW + iu) * 4;
            const uint8_t *p10 = p00 + 4, *p01 = p00 + SW * 4, *p11 = p01 + 4;
            const float w00 = (1 - fu) * (1 - fv), w10 = fu * (1 - fv), w01 = (1 - fu) * fv, w11 = fu * fv;
            const float a = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11) * (fade / 255.0f);
            if (a < 0.004f) {
                continue;
            }
            const float r = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) * fade;
            const float g = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) * fade;
            const float b = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) * fade;
            blend565(row + x, r, g, b, 1.0f - a);
        }
    }
}

void icefish_blit(const icefish_t *s, uint16_t *fb, size_t stride)
{
    if (!s || !fb) {
        return;
    }
    for (int y = 0; y < RES; ++y) {
        memcpy(fb + (size_t)y * stride, ICE_BG + (size_t)y * ICE_BG_W, RES * sizeof(uint16_t));
    }
    draw_bubbles(s, fb, stride, false);
    /* The smaller fish swims deeper, so draw it first. */
    draw_fish(s, &s->fish[1], fb, stride);
    draw_fish(s, &s->fish[0], fb, stride);
    draw_bubbles(s, fb, stride, true);
}

icefish_stats_t icefish_stats(const icefish_t *s)
{
    icefish_stats_t st = {0};
    if (!s) {
        return st;
    }
    st.tick = s->tick;
    st.touch = s->touch;
    st.bubbles = BUBBLE_N;
    return st;
}
