// SPDX-License-Identifier: Apache-2.0
/* Butterfly scene. Each wing pair is a textured plane hinged on the body
 * axis; the wing textures (shape, veins, rim and per-look intensity) are
 * baked once at startup and every frame is rendered by inverse perspective
 * mapping, then a quarter-resolution bloom is added on top.
 *
 * World space: camera at the origin looking +z, x right, y up. */
#include "private/butterfly.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RES BF_RES
#define NPIX (RES * RES)
#define FOCAL 520.0f
#define CEN_X 240.0f
#define CEN_Y 236.0f
#define BASE_Z 3.0f

/* Wing texture: a along the body (forward +), b outward from the hinge. */
#define TW 256
#define TH 224
#define A_MIN (-0.80f)
#define A_MAX 0.62f
#define B_MAX 1.16f

#define GQ 4
#define GRES (RES / GQ)

#define PART_COUNT 900
#define SPARKLE_COUNT 26
#define DUST_COUNT 40
#define TRACK_COUNT 3
#define TAG_COUNT 8
#define AUTO_SPIN 0.011f
#define SKIN_SWAP_AT 10
#define SKIN_BURST_TICKS 40
#define LABEL_TICKS 60

enum { SKIN_GLASS, SKIN_XRAY, SKIN_HOLO, SKIN_COUNT };
enum { P_IDLE, P_BURST, P_SWARM, P_REFORM };

typedef struct {
    float x, y, z;
} v3;

typedef struct {
    float a, b;
} p2;

typedef struct {
    v3 o;           /* body centre, on the wing hinge */
    v3 f, u, s;     /* forward, up, side (+s = wing 0) */
    v3 wb[2];       /* outward axis of each wing */
} pose_t;

typedef struct {
    float a, b;
    float x, y, z, vx, vy, vz;
    float orb_r, orb_w, orb_p, orb_t;
    uint16_t tu, tv;
    uint8_t side;
} particle_t;

typedef struct {
    float x, y, z, v;
} dust_t;

typedef struct {
    uint16_t part;
    uint8_t size;
    uint8_t label;
} track_t;

struct butterfly {
    uint8_t *frame;
    uint8_t *val[SKIN_COUNT];
    uint8_t *idx[SKIN_COUNT];
    uint16_t *glow;
    uint16_t *glow_tmp;
    particle_t *parts;
    uint32_t rng;
    uint32_t tick;

    uint8_t skin;
    uint8_t next_skin;
    bool skin_pending;
    uint16_t label_timer;

    float flap, yaw, pitch, vyaw;
    pose_t pose;

    bool touch;
    float lastx, lasty;
    float swarm_x, swarm_y;

    uint8_t pmode;
    uint16_t ptimer;
    uint16_t pdur;
    float wing_alpha;

    float spark_phase[SPARKLE_COUNT];
    dust_t dust[DUST_COUNT];
    track_t tracks[TRACK_COUNT];
    uint16_t tags[TAG_COUNT];

    uint8_t base_pal[SKIN_COUNT][256][3];
    uint16_t pk[2][256][3];

    int bx0, by0, bx1, by1;
    int16_t gx_tab[RES];
    uint8_t gw_tab[RES];
};

/* ------------------------------------------------------------- helpers */

static inline v3 V(float x, float y, float z)
{
    return (v3){x, y, z};
}
static inline v3 vadd(v3 a, v3 b)
{
    return V(a.x + b.x, a.y + b.y, a.z + b.z);
}
static inline v3 vscale(v3 a, float k)
{
    return V(a.x * k, a.y * k, a.z * k);
}
static inline float vdot(v3 a, v3 b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
static inline v3 vcross(v3 a, v3 b)
{
    return V(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline v3 rot_y(v3 v, float c, float s)
{
    return V(v.x * c + v.z * s, v.y, -v.x * s + v.z * c);
}

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float smooth(float e0, float e1, float x)
{
    const float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
static inline float sq(float x)
{
    return x * x;
}

static uint32_t rnd(butterfly_t *b)
{
    uint32_t x = b->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    b->rng = x;
    return x;
}
static float frand(butterfly_t *b, float lo, float hi)
{
    return lo + (hi - lo) * (float)(rnd(b) & 0xffffff) / 16777216.0f;
}
static uint32_t hash3(uint32_t x, uint32_t y, uint32_t z)
{
    uint32_t h = x * 374761393U + y * 668265263U + z * 2147483647U;
    h = (h ^ (h >> 13)) * 1274126177U;
    return h ^ (h >> 16);
}

static inline bool project(v3 p, float *sx, float *sy)
{
    if (p.z < 0.2f) {
        return false;
    }
    const float k = FOCAL / p.z;
    *sx = CEN_X + p.x * k;
    *sy = CEN_Y - p.y * k;
    return true;
}

static inline void grow_box(butterfly_t *b, int x0, int y0, int x1, int y1)
{
    if (x0 < b->bx0) b->bx0 = x0;
    if (y0 < b->by0) b->by0 = y0;
    if (x1 > b->bx1) b->bx1 = x1;
    if (y1 > b->by1) b->by1 = y1;
}

static inline void add_px(uint8_t *p, int r, int g, int bl)
{
    r += p[0];
    g += p[1];
    bl += p[2];
    p[0] = (uint8_t)(r > 255 ? 255 : r);
    p[1] = (uint8_t)(g > 255 ? 255 : g);
    p[2] = (uint8_t)(bl > 255 ? 255 : bl);
}

static inline void add_at(butterfly_t *b, int x, int y, float r, float g, float bl)
{
    if ((unsigned)x >= RES || (unsigned)y >= RES) {
        return;
    }
    add_px(b->frame + ((size_t)y * RES + x) * 3, (int)r, (int)g, (int)bl);
}

static inline void blend_at(butterfly_t *b, int x, int y, float r, float g, float bl, float a)
{
    if ((unsigned)x >= RES || (unsigned)y >= RES || a <= 0.0f) {
        return;
    }
    uint8_t *p = b->frame + ((size_t)y * RES + x) * 3;
    p[0] = (uint8_t)clampf(p[0] + (r - p[0]) * a, 0.0f, 255.0f);
    p[1] = (uint8_t)clampf(p[1] + (g - p[1]) * a, 0.0f, 255.0f);
    p[2] = (uint8_t)clampf(p[2] + (bl - p[2]) * a, 0.0f, 255.0f);
}

/* Soft additive line; each step splats bilinearly onto four pixels. */
static void line_add(butterfly_t *b, float x0, float y0, float x1, float y1, float r, float g,
                     float bl)
{
    const float dx = x1 - x0, dy = y1 - y0;
    const int n = (int)fmaxf(fabsf(dx), fabsf(dy)) + 1;
    if (n > 2000) {
        return;
    }
    for (int i = 0; i <= n; ++i) {
        const float t = (float)i / (float)n;
        const float x = x0 + dx * t - 0.5f, y = y0 + dy * t - 0.5f;
        const int ix = (int)floorf(x), iy = (int)floorf(y);
        const float fx = x - ix, fy = y - iy;
        const float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
        add_at(b, ix, iy, r * w00, g * w00, bl * w00);
        add_at(b, ix + 1, iy, r * w10, g * w10, bl * w10);
        add_at(b, ix, iy + 1, r * w01, g * w01, bl * w01);
        add_at(b, ix + 1, iy + 1, r * w11, g * w11, bl * w11);
    }
}

static void rect_outline(butterfly_t *b, int x0, int y0, int x1, int y1, float r, float g, float bl)
{
    for (int x = x0; x <= x1; ++x) {
        blend_at(b, x, y0, r, g, bl, 1.0f);
        blend_at(b, x, y1, r, g, bl, 1.0f);
    }
    for (int y = y0 + 1; y < y1; ++y) {
        blend_at(b, x0, y, r, g, bl, 1.0f);
        blend_at(b, x1, y, r, g, bl, 1.0f);
    }
}

static void rect_darken(butterfly_t *b, int x0, int y0, int x1, int y1, int keep_q8)
{
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 >= RES ? RES - 1 : x1;
    y1 = y1 >= RES ? RES - 1 : y1;
    for (int y = y0; y <= y1; ++y) {
        uint8_t *p = b->frame + ((size_t)y * RES + x0) * 3;
        for (int x = x0; x <= x1; ++x, p += 3) {
            p[0] = (uint8_t)((p[0] * keep_q8) >> 8);
            p[1] = (uint8_t)((p[1] * keep_q8) >> 8);
            p[2] = (uint8_t)((p[2] * keep_q8) >> 8);
        }
    }
}

/* ---------------------------------------------------------------- font */

typedef struct {
    char c;
    uint8_t rows[7];
} glyph_t;

static const glyph_t FONT[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}}, {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}}, {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}}, {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}}, {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}}, {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}}, {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}}, {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}}, {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}}, {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}}, {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}}, {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}}, {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}}, {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}}, {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}}, {'x', {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}},
    {'y', {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E}}, {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}}, {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
};

static const uint8_t *glyph(char c)
{
    for (size_t i = 0; i < sizeof(FONT) / sizeof(FONT[0]); ++i) {
        if (FONT[i].c == c) {
            return FONT[i].rows;
        }
    }
    return NULL;
}

static int text_width(const char *s, int scale)
{
    return (int)strlen(s) * 6 * scale - scale;
}

static void draw_text(butterfly_t *b, int x, int y, const char *s, int scale, float r, float g,
                      float bl, float a)
{
    for (; *s; ++s, x += 6 * scale) {
        const uint8_t *rows = glyph(*s);
        if (!rows) {
            continue;
        }
        for (int j = 0; j < 7; ++j) {
            for (int i = 0; i < 5; ++i) {
                if (!(rows[j] & (0x10 >> i))) {
                    continue;
                }
                for (int yy = 0; yy < scale; ++yy) {
                    for (int xx = 0; xx < scale; ++xx) {
                        blend_at(b, x + i * scale + xx, y + j * scale + yy, r, g, bl, a);
                    }
                }
            }
        }
    }
}

static void fmt_num(char *out, unsigned v, int digits)
{
    out[digits] = 0;
    for (int i = digits - 1; i >= 0; --i) {
        out[i] = (char)('0' + v % 10);
        v /= 10;
    }
}

/* ---------------------------------------------------------- wing bake */

#define SUB 10
#define CTRL 12
#define POLY_MAX (CTRL * SUB)

static const p2 FORE_CTRL[CTRL] = {
    {0.06f, 0.02f},  {0.22f, 0.22f},  {0.38f, 0.52f}, {0.50f, 0.84f},
    {0.50f, 1.02f},  {0.40f, 1.09f},  {0.24f, 1.01f}, {0.08f, 0.88f},
    {-0.07f, 0.73f}, {-0.11f, 0.52f}, {-0.09f, 0.28f}, {-0.03f, 0.08f},
};
static const p2 HIND_CTRL[CTRL] = {
    {0.02f, 0.04f},  {0.06f, 0.30f},  {0.03f, 0.56f},  {-0.07f, 0.74f},
    {-0.23f, 0.82f}, {-0.41f, 0.78f}, {-0.55f, 0.64f}, {-0.63f, 0.48f},
    {-0.74f, 0.36f}, {-0.59f, 0.24f}, {-0.40f, 0.12f}, {-0.18f, 0.03f},
};

static int build_poly(const p2 *c, p2 *out)
{
    int m = 0;
    for (int i = 0; i < CTRL; ++i) {
        const p2 p0 = c[(i + CTRL - 1) % CTRL], p1 = c[i], q2 = c[(i + 1) % CTRL],
                 p3 = c[(i + 2) % CTRL];
        for (int k = 0; k < SUB; ++k) {
            const float t = (float)k / SUB, t2 = t * t, t3 = t2 * t;
            out[m].a = 0.5f * (2 * p1.a + (-p0.a + q2.a) * t + (2 * p0.a - 5 * p1.a + 4 * q2.a - p3.a) * t2 +
                               (-p0.a + 3 * p1.a - 3 * q2.a + p3.a) * t3);
            out[m].b = 0.5f * (2 * p1.b + (-p0.b + q2.b) * t + (2 * p0.b - 5 * p1.b + 4 * q2.b - p3.b) * t2 +
                               (-p0.b + 3 * p1.b - 3 * q2.b + p3.b) * t3);
            ++m;
        }
    }
    return m;
}

/* Signed distance to a closed polygon: positive inside. */
static float poly_sd(const p2 *poly, int m, float a, float b)
{
    bool in = false;
    float best = 1e9f;
    for (int i = 0, j = m - 1; i < m; j = i++) {
        const p2 pi = poly[i], pj = poly[j];
        if ((pi.b > b) != (pj.b > b) && a < (pj.a - pi.a) * (b - pi.b) / (pj.b - pi.b) + pi.a) {
            in = !in;
        }
        const float ex = pj.a - pi.a, ey = pj.b - pi.b;
        const float wx = a - pi.a, wy = b - pi.b;
        const float t = clampf((wx * ex + wy * ey) / (ex * ex + ey * ey + 1e-9f), 0.0f, 1.0f);
        const float d = sq(wx - ex * t) + sq(wy - ey * t);
        if (d < best) {
            best = d;
        }
    }
    return in ? sqrtf(best) : -sqrtf(best);
}

static void phi_range(const p2 *poly, int m, p2 root, float *lo, float *hi)
{
    *lo = 1e9f;
    *hi = -1e9f;
    for (int i = 0; i < m; ++i) {
        const float da = poly[i].a - root.a, db = poly[i].b - root.b;
        if (da * da + db * db < 0.04f) {
            continue;
        }
        const float p = atan2f(db, da);
        *lo = fminf(*lo, p);
        *hi = fmaxf(*hi, p);
    }
    const float pad = (*hi - *lo) * 0.06f;
    *lo += pad;
    *hi -= pad;
}

static bool bake_wings(butterfly_t *b)
{
    p2 *poly[2];
    poly[0] = malloc(sizeof(p2) * POLY_MAX);
    poly[1] = malloc(sizeof(p2) * POLY_MAX);
    uint8_t *cov8 = malloc(TW * TH);
    if (!poly[0] || !poly[1] || !cov8) {
        free(poly[0]);
        free(poly[1]);
        free(cov8);
        return false;
    }
    const int m0 = build_poly(FORE_CTRL, poly[0]);
    const int m1 = build_poly(HIND_CTRL, poly[1]);
    const int m[2] = {m0, m1};
    const p2 root[2] = {{0.02f, 0.03f}, {-0.03f, 0.03f}};
    const int veins[2] = {9, 8};
    float lo[2], hi[2];
    phi_range(poly[0], m0, root[0], &lo[0], &hi[0]);
    phi_range(poly[1], m1, root[1], &lo[1], &hi[1]);

    const float texel = (A_MAX - A_MIN) / TW;
    for (int j = 0; j < TH; ++j) {
        const float bb = (j + 0.5f) * B_MAX / TH;
        for (int i = 0; i < TW; ++i) {
            const float aa = A_MIN + (i + 0.5f) * texel;
            const size_t o = (size_t)j * TW + i;
            float sd[2];
            for (int w = 0; w < 2; ++w) {
                sd[w] = poly_sd(poly[w], m[w], aa, bb);
            }
            const int w = sd[0] >= sd[1] ? 0 : 1;
            const float d = sd[w];
            for (int s = 0; s < SKIN_COUNT; ++s) {
                b->val[s][o] = 0;
                b->idx[s][o] = 0;
            }
            cov8[o] = 0;
            if (d < -0.03f) {
                continue;
            }
            const float cov = clampf(0.5f + d / texel, 0.0f, 1.0f);
            const float cov_soft = clampf(0.5f + d / 0.02f, 0.0f, 1.0f);
            cov8[o] = (uint8_t)(cov * 255.0f);
            const float din = fmaxf(d, 0.0f);
            const float da = aa - root[w].a, db = bb - root[w].b;
            const float r = sqrtf(da * da + db * db);
            const float phi = atan2f(db, da);

            const float span = (hi[w] - lo[w]) / (veins[w] - 1);
            const float fv = (phi - lo[w]) / span;
            const float dphi = (fv - roundf(fv)) * span;
            float vein = expf(-sq(r * dphi / 0.009f)) * smooth(0.06f, 0.18f, r);
            if (fv < -0.5f || fv > veins[w] - 0.5f) {
                vein = 0.0f;
            }
            const float margin = expf(-sq((din - 0.055f) / 0.008f));
            vein = fmaxf(vein, margin * 0.8f) * smooth(0.0f, 0.02f, din);

            /* Glass: bright thick rim, glossy ridges along veins, liquid
             * highlight bands; hue index drifts across the wing. */
            {
                const float rim = expf(-din / 0.022f), rim2 = expf(-din / 0.09f);
                const float gloss = powf(0.5f + 0.5f * sinf(r * 16.0f - phi * 4.0f + w * 1.7f), 10.0f);
                const float I = 0.26f + 0.9f * rim + 0.35f * rim2 + 0.45f * vein +
                                0.55f * gloss * smooth(0.2f, 0.6f, r);
                b->val[SKIN_GLASS][o] = (uint8_t)fminf(255.0f, cov * I * 205.0f);
                b->idx[SKIN_GLASS][o] = (uint8_t)((int)(r * 150.0f + phi * 40.0f + din * 300.0f + w * 60) & 255);
            }
            /* X-ray: glowing feathered edge, fibrous radial streaks, a dotted
             * dark band just inside the margin. */
            {
                const float edge = expf(-din / 0.05f);
                const float fib = powf(0.5f + 0.5f * sinf(phi * 110.0f + sinf(r * 9.0f) * 2.0f), 6.0f);
                const float spots = expf(-sq((din - 0.07f) / 0.014f)) *
                                    (sinf(phi * 70.0f + w) > 0.3f ? 1.0f : 0.0f);
                const float I = (0.10f + 0.95f * edge + 0.35f * fib * smooth(0.0f, 0.45f, r) +
                                 0.35f * vein) * (1.0f - 0.75f * spots);
                const float Ic = clampf(I, 0.0f, 1.0f);
                b->val[SKIN_XRAY][o] = (uint8_t)(cov_soft * (0.35f + 0.65f * Ic) * 255.0f);
                b->idx[SKIN_XRAY][o] = (uint8_t)fminf(255.0f, Ic * 230.0f + 20.0f);
            }
            /* Hologram: blocky cells of random brightness, scanlines. */
            {
                const uint32_t h = hash3((uint32_t)i >> 3, (uint32_t)j >> 3, (uint32_t)w);
                const float hb = (float)(h & 255) / 255.0f;
                const float rim = expf(-din / 0.03f);
                float I = 0.18f + 0.55f * hb * hb + 0.9f * rim + 0.55f * vein;
                if ((j & 3) == 0) {
                    I *= 0.55f;
                }
                b->val[SKIN_HOLO][o] = (uint8_t)fminf(255.0f, cov * fminf(1.2f, I) * 150.0f);
                b->idx[SKIN_HOLO][o] = (uint8_t)((((h >> 8) & 127) + (int)(r * 120.0f)) & 255);
            }
        }
    }

    /* Particle homes: random points well inside the wings. */
    int n = 0, guard = 0;
    while (n < PART_COUNT && guard++ < PART_COUNT * 200) {
        const int i = (int)(rnd(b) % TW), j = (int)(rnd(b) % TH);
        if (cov8[(size_t)j * TW + i] < 200) {
            continue;
        }
        particle_t *p = &b->parts[n++];
        p->tu = (uint16_t)i;
        p->tv = (uint16_t)j;
        p->a = A_MIN + (i + 0.5f) * texel;
        p->b = (j + 0.5f) * B_MAX / TH;
        p->side = (uint8_t)(rnd(b) & 1);
        p->orb_r = frand(b, 0.08f, 0.55f);
        p->orb_w = frand(b, 0.03f, 0.09f) * ((rnd(b) & 1) ? 1.0f : -1.0f);
        p->orb_p = frand(b, 0.0f, 6.2832f);
        p->orb_t = frand(b, -1.2f, 1.2f);
    }
    for (; n < PART_COUNT; ++n) {
        b->parts[n] = b->parts[n % 16];
    }
    free(poly[0]);
    free(poly[1]);
    free(cov8);
    return true;
}

/* ------------------------------------------------------------ palettes */

static void ramp(const float (*stops)[4], int n, float pos, float out[3])
{
    for (int i = 0; i < n - 1; ++i) {
        if (pos <= stops[i + 1][0] || i == n - 2) {
            const float t = clampf((pos - stops[i][0]) / (stops[i + 1][0] - stops[i][0]), 0.0f, 1.0f);
            for (int c = 0; c < 3; ++c) {
                out[c] = stops[i][c + 1] + (stops[i + 1][c + 1] - stops[i][c + 1]) * t;
            }
            return;
        }
    }
}

static void build_static_palettes(butterfly_t *b)
{
    static const float glass[5][4] = {
        {0, 255, 186, 228}, {64, 255, 212, 168}, {128, 222, 186, 255}, {192, 168, 212, 255}, {256, 255, 186, 228},
    };
    static const float xray[5][4] = {
        {0, 5, 15, 45}, {90, 25, 80, 190}, {170, 90, 170, 255}, {230, 190, 230, 255}, {256, 240, 250, 255},
    };
    for (int i = 0; i < 256; ++i) {
        float c[3];
        ramp(glass, 5, (float)i, c);
        for (int k = 0; k < 3; ++k) b->base_pal[SKIN_GLASS][i][k] = (uint8_t)c[k];
        ramp(xray, 5, (float)i, c);
        for (int k = 0; k < 3; ++k) b->base_pal[SKIN_XRAY][i][k] = (uint8_t)c[k];
    }
}

/* Hologram hue slowly swings from magenta to cyan and back. */
static void build_holo_palette(butterfly_t *b)
{
    static const float mag[5][4] = {
        {0, 255, 40, 180}, {64, 255, 110, 215}, {128, 255, 190, 240}, {192, 170, 60, 255}, {256, 255, 40, 180},
    };
    static const float cyan[5][4] = {
        {0, 40, 220, 255}, {64, 120, 230, 255}, {128, 200, 250, 255}, {192, 60, 120, 255}, {256, 40, 220, 255},
    };
    const float mix = smooth(0.15f, 0.85f, 0.5f + 0.5f * sinf(b->tick * 0.0065f - 1.4f));
    for (int i = 0; i < 256; ++i) {
        float a[3], c[3];
        ramp(mag, 5, (float)i, a);
        ramp(cyan, 5, (float)i, c);
        for (int k = 0; k < 3; ++k) {
            b->base_pal[SKIN_HOLO][i][k] = (uint8_t)(a[k] + (c[k] - a[k]) * mix);
        }
    }
}

/* --------------------------------------------------------------- pose */

static void build_pose(butterfly_t *b)
{
    const float t = b->tick / 30.0f;
    const float theta = 0.72f + 0.62f * sinf(b->flap);
    const float roll = 0.10f * sinf(t * 0.9f);
    const float cp = cosf(b->pitch), sp = sinf(b->pitch);
    v3 f = V(cp, sp, 0.0f), u = V(-sp, cp, 0.0f), s = V(0.0f, 0.0f, 1.0f);
    const float cr = cosf(roll), sr = sinf(roll);
    const v3 u2 = vadd(vscale(u, cr), vscale(s, sr));
    const v3 s2 = vadd(vscale(s, cr), vscale(u, -sr));
    const float cy = cosf(b->yaw), sy = sinf(b->yaw);
    pose_t *p = &b->pose;
    p->f = rot_y(f, cy, sy);
    p->u = rot_y(u2, cy, sy);
    p->s = rot_y(s2, cy, sy);
    const float ct = cosf(theta), st = sinf(theta);
    p->wb[0] = vadd(vscale(p->s, ct), vscale(p->u, st));
    p->wb[1] = vadd(vscale(p->s, -ct), vscale(p->u, st));
    p->o = V(0.12f * sinf(t * 0.37f), 0.10f * sinf(t * 0.53f) - 0.05f * cosf(b->flap) - 0.30f,
             BASE_Z + 0.2f * sinf(t * 0.29f));
}

static inline v3 wing_point(const pose_t *p, int side, float a, float bb)
{
    return vadd(p->o, vadd(vscale(p->f, a), vscale(p->wb[side], bb)));
}

/* ---------------------------------------------------------- particles */

static void particles_start(butterfly_t *b, uint8_t mode, float strength)
{
    for (int i = 0; i < PART_COUNT; ++i) {
        particle_t *p = &b->parts[i];
        if (b->pmode == P_IDLE) {
            const v3 h = wing_point(&b->pose, p->side, p->a, p->b);
            p->x = h.x;
            p->y = h.y;
            p->z = h.z;
            p->vx = p->vy = p->vz = 0.0f;
        }
        p->vx += frand(b, -1.0f, 1.0f) * 0.045f * strength;
        p->vy += frand(b, -1.0f, 1.0f) * 0.045f * strength;
        p->vz += frand(b, -1.0f, 1.0f) * 0.045f * strength;
    }
    b->pmode = mode;
    b->ptimer = 0;
}

static void update_particles(butterfly_t *b)
{
    if (b->pmode == P_IDLE) {
        b->wing_alpha = fminf(1.0f, b->wing_alpha + 0.1f);
        return;
    }
    b->ptimer++;
    const pose_t *pose = &b->pose;
    v3 target = V(0, 0, 0);
    if (b->pmode == P_SWARM) {
        const float z = BASE_Z;
        target = V((b->swarm_x * RES - CEN_X) / FOCAL * z, -(b->swarm_y * RES - CEN_Y) / FOCAL * z, z);
    }
    float spread = 0.0f;
    for (int i = 0; i < PART_COUNT; ++i) {
        particle_t *p = &b->parts[i];
        float k, drag;
        v3 goal;
        if (b->pmode == P_SWARM) {
            const float ang = p->orb_p + b->tick * p->orb_w;
            const float c = cosf(ang) * p->orb_r, s = sinf(ang) * p->orb_r;
            goal = V(target.x + c, target.y + s * cosf(p->orb_t), target.z + s * sinf(p->orb_t));
            k = 0.05f;
            drag = 0.86f;
        } else {
            goal = wing_point(pose, p->side, p->a, p->b);
            const bool free_flight = b->pmode == P_BURST && b->ptimer < b->pdur / 3;
            k = free_flight ? 0.0f : (b->pmode == P_REFORM ? 0.10f : 0.08f);
            drag = free_flight ? 0.95f : 0.78f;
        }
        p->vx = (p->vx + (goal.x - p->x) * k) * drag;
        p->vy = (p->vy + (goal.y - p->y) * k) * drag;
        p->vz = (p->vz + (goal.z - p->z) * k) * drag;
        p->x += p->vx;
        p->y += p->vy;
        p->z += p->vz;
        spread += fabsf(goal.x - p->x) + fabsf(goal.y - p->y) + fabsf(goal.z - p->z);
    }
    spread /= PART_COUNT;

    if (b->pmode == P_SWARM) {
        b->wing_alpha = fmaxf(0.0f, b->wing_alpha - 0.15f);
    } else if (b->pmode == P_BURST) {
        if (b->ptimer < b->pdur / 2) {
            b->wing_alpha = fmaxf(0.0f, b->wing_alpha - 0.2f);
        } else {
            b->wing_alpha = clampf((float)(b->ptimer - b->pdur / 2) / (b->pdur / 2), 0.0f, 1.0f);
        }
        if (b->ptimer >= b->pdur) {
            b->pmode = P_IDLE;
        }
    } else if (b->pmode == P_REFORM) {
        b->wing_alpha = fmaxf(b->wing_alpha, clampf(1.0f - spread * 6.0f, 0.0f, 1.0f));
        if (b->ptimer > 45 || (spread < 0.02f && b->ptimer > 15)) {
            b->pmode = P_IDLE;
        }
    }
}

/* ------------------------------------------------------------ renderer */

static void wing_palette(butterfly_t *b, int side, int out)
{
    const pose_t *p = &b->pose;
    const v3 n = vcross(p->f, p->wb[side]);
    const v3 c = wing_point(p, side, -0.1f, 0.5f);
    const float len = sqrtf(vdot(c, c));
    const float facing = fabsf(vdot(n, c)) / (len + 1e-6f);
    float k = 1.0f;
    int shift = 0;
    switch (b->skin) {
    case SKIN_GLASS:
        k = 0.78f + 0.55f * (1.0f - facing);
        shift = (int)(facing * 90.0f + b->tick * 0.6f) + side * 23;
        break;
    case SKIN_XRAY:
        k = 0.85f + 0.3f * (1.0f - facing);
        break;
    default:
        k = 0.9f + 0.25f * (1.0f - facing);
        shift = (int)(b->tick * 0.8f);
        break;
    }
    k *= b->wing_alpha;
    const uint8_t (*base)[3] = b->base_pal[b->skin];
    for (int i = 0; i < 256; ++i) {
        const uint8_t *c3 = base[(i + shift) & 255];
        for (int ch = 0; ch < 3; ++ch) {
            b->pk[out][i][ch] = (uint16_t)(c3[ch] * k);
        }
    }
}

static void render_wing(butterfly_t *b, int side, int pal)
{
    const pose_t *p = &b->pose;
    const v3 A = p->f, B = p->wb[side], O = p->o;
    const v3 N = vcross(A, B);
    const float ca[4] = {A_MIN, A_MAX, A_MAX, A_MIN}, cb[4] = {0.0f, 0.0f, B_MAX, B_MAX};
    float qx[4], qy[4], ymin = 1e9f, ymax = -1e9f;
    for (int k = 0; k < 4; ++k) {
        if (!project(wing_point(p, side, ca[k], cb[k]), &qx[k], &qy[k])) {
            return;
        }
        ymin = fminf(ymin, qy[k]);
        ymax = fmaxf(ymax, qy[k]);
    }
    const int y0 = (int)fmaxf(0.0f, floorf(ymin)), y1 = (int)fminf(RES - 1.0f, ceilf(ymax));
    const float NO = vdot(N, O), AO = vdot(A, O), BO = vdot(B, O);
    const float su = TW / (A_MAX - A_MIN), sv = TH / B_MAX;
    const uint8_t *val = b->val[b->skin], *ix = b->idx[b->skin];
    const uint16_t (*pk)[3] = b->pk[pal];
    const float step = 1.0f / FOCAL;
    int bx0 = RES, bx1 = -1;
    for (int y = y0; y <= y1; ++y) {
        const float yc = y + 0.5f;
        float xl = 1e9f, xr = -1e9f;
        for (int e = 0; e < 4; ++e) {
            const int e2 = (e + 1) & 3;
            const float ya = qy[e], yb = qy[e2];
            if ((yc < ya && yc < yb) || (yc > ya && yc > yb) || fabsf(yb - ya) < 1e-4f) {
                continue;
            }
            const float x = qx[e] + (yc - ya) * (qx[e2] - qx[e]) / (yb - ya);
            xl = fminf(xl, x);
            xr = fmaxf(xr, x);
        }
        if (xl > xr) {
            continue;
        }
        const int xs = (int)fmaxf(0.0f, floorf(xl)), xe = (int)fminf(RES - 1.0f, ceilf(xr));
        if (xs > xe) {
            continue;
        }
        const float dy = -(yc - CEN_Y) / FOCAL;
        const float dx = (xs + 0.5f - CEN_X) / FOCAL;
        float nd = N.x * dx + N.y * dy + N.z;
        float ad = A.x * dx + A.y * dy + A.z;
        float bd = B.x * dx + B.y * dy + B.z;
        const float ndi = N.x * step, adi = A.x * step, bdi = B.x * step;
        uint8_t *px = b->frame + ((size_t)y * RES + xs) * 3;
        for (int x = xs; x <= xe; ++x, px += 3, nd += ndi, ad += adi, bd += bdi) {
            if (fabsf(nd) < 1e-5f) {
                continue;
            }
            const float t = NO / nd;
            const float u = (t * ad - AO - A_MIN) * su - 0.5f;
            const float v = (t * bd - BO) * sv - 0.5f;
            if (!(u >= 0.0f && v >= 0.0f && u < TW - 1.0f && v < TH - 1.0f)) {
                continue;
            }
            const int iu = (int)u, iv = (int)v;
            const float fu = u - iu, fv = v - iv;
            const uint8_t *t0 = val + (size_t)iv * TW + iu;
            const int s00 = t0[0], s01 = t0[1], s10 = t0[TW], s11 = t0[TW + 1];
            if (!(s00 | s01 | s10 | s11)) {
                continue;
            }
            const float top = s00 + (s01 - s00) * fu, bot = s10 + (s11 - s10) * fu;
            const int vv = (int)(top + (bot - top) * fv);
            const int ii = ix[(size_t)(iv + (fv > 0.5f)) * TW + iu + (fu > 0.5f)];
            add_px(px, (pk[ii][0] * vv) >> 8, (pk[ii][1] * vv) >> 8, (pk[ii][2] * vv) >> 8);
            if (x < bx0) bx0 = x;
            if (x > bx1) bx1 = x;
        }
    }
    if (bx1 >= bx0) {
        grow_box(b, bx0, y0, bx1, y1);
    }
}

static void draw_ball(butterfly_t *b, float cx, float cy, float r, const float col[3], float alpha,
                      float spec)
{
    if (r < 0.6f || alpha <= 0.01f) {
        return;
    }
    const int x0 = (int)floorf(cx - r - 1), x1 = (int)ceilf(cx + r + 1);
    const int y0 = (int)floorf(cy - r - 1), y1 = (int)ceilf(cy + r + 1);
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const float qx = (x + 0.5f - cx) / r, qy = (y + 0.5f - cy) / r;
            const float d2 = qx * qx + qy * qy;
            const float d = sqrtf(d2);
            const float cov = clampf((1.0f - d) * r + 0.5f, 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            const float nz = sqrtf(fmaxf(0.0f, 1.0f - d2));
            const float lam = fmaxf(0.0f, -0.45f * qx - 0.55f * qy + 0.70f * nz);
            const float shade = 0.22f + 0.85f * lam;
            const float sp = powf(lam, 16.0f) * spec * 255.0f;
            const float rim = powf(1.0f - nz, 3.0f) * 0.7f;
            blend_at(b, x, y, col[0] * (shade + rim) + sp, col[1] * (shade + rim) + sp,
                     col[2] * (shade + rim) + sp, alpha * cov);
        }
    }
    grow_box(b, x0, y0, x1, y1);
}

typedef struct {
    float sx, sy, r, z;
    uint8_t kind;
} ball_t;

static int cmp_ball(const void *a, const void *c)
{
    const float za = ((const ball_t *)a)->z, zc = ((const ball_t *)c)->z;
    return za < zc ? 1 : (za > zc ? -1 : 0);
}

static void render_body(butterfly_t *b)
{
    static const float BODY[3][3][3] = {
        /* head/thorax, abdomen, abdomen ring */
        {{215, 160, 255}, {150, 70, 235}, {255, 190, 150}},
        {{110, 170, 240}, {60, 120, 220}, {150, 200, 255}},
        {{255, 150, 235}, {230, 80, 200}, {255, 230, 250}},
    };
    static const float ANT[3][3] = {{255, 205, 175}, {140, 190, 255}, {255, 130, 225}};
    const pose_t *p = &b->pose;
    const float alpha = b->wing_alpha * (b->skin == SKIN_XRAY ? 0.75f : 0.95f);
    if (alpha <= 0.01f) {
        return;
    }
    ball_t balls[16];
    int n = 0;
    /* head, thorax, then a tapering abdomen */
    static const float SEG[14][3] = {
        {0.36f, 0.065f, 0}, {0.25f, 0.080f, 0}, {0.16f, 0.088f, 0}, {0.07f, 0.084f, 0},
        {-0.02f, 0.074f, 1}, {-0.09f, 0.070f, 2}, {-0.16f, 0.066f, 1}, {-0.23f, 0.061f, 2},
        {-0.30f, 0.056f, 1}, {-0.37f, 0.050f, 2}, {-0.43f, 0.044f, 1}, {-0.49f, 0.038f, 2},
        {-0.54f, 0.031f, 1}, {-0.58f, 0.024f, 1},
    };
    const v3 down = vscale(p->u, -0.03f);
    for (int i = 0; i < 14; ++i) {
        const v3 c = vadd(vadd(p->o, down), vscale(p->f, SEG[i][0]));
        ball_t *bl = &balls[n];
        if (!project(c, &bl->sx, &bl->sy)) {
            continue;
        }
        bl->r = SEG[i][1] * FOCAL / c.z;
        bl->z = c.z;
        bl->kind = (uint8_t)SEG[i][2];
        ++n;
    }
    qsort(balls, (size_t)n, sizeof(ball_t), cmp_ball);
    for (int i = 0; i < n; ++i) {
        draw_ball(b, balls[i].sx, balls[i].sy, balls[i].r, BODY[b->skin][balls[i].kind], alpha,
                  b->skin == SKIN_XRAY ? 0.4f : 1.0f);
    }
    /* antennae: gently curved, clubbed tips */
    for (int side = -1; side <= 1; side += 2) {
        float px = 0, py = 0;
        bool have = false;
        for (int k = 0; k <= 8; ++k) {
            const float t = k / 8.0f;
            const v3 c = vadd(p->o, vadd(vscale(p->f, 0.40f + 0.38f * t),
                                         vadd(vscale(p->u, 0.03f + 0.30f * t * (1.4f - 0.4f * t)),
                                              vscale(p->s, side * 0.12f * t))));
            float sx, sy;
            if (!project(c, &sx, &sy)) {
                have = false;
                continue;
            }
            if (have) {
                const float* col = ANT[b->skin];
                line_add(b, px, py, sx, sy, col[0] * 0.7f * alpha, col[1] * 0.7f * alpha,
                         col[2] * 0.7f * alpha);
            }
            px = sx;
            py = sy;
            have = true;
        }
        if (have) {
            draw_ball(b, px, py, 3.0f, ANT[b->skin], alpha, 0.6f);
        }
    }
}

static void render_particles(butterfly_t *b)
{
    if (b->pmode == P_IDLE) {
        return;
    }
    const uint8_t (*base)[3] = b->base_pal[b->skin];
    const uint8_t *ix = b->idx[b->skin];
    const float glow = 1.0f - 0.7f * b->wing_alpha;
    for (int i = 0; i < PART_COUNT; ++i) {
        const particle_t *p = &b->parts[i];
        float sx, sy;
        if (!project(V(p->x, p->y, p->z), &sx, &sy)) {
            continue;
        }
        const uint8_t *c = base[(ix[(size_t)p->tv * TW + p->tu] + (b->skin == SKIN_XRAY ? 60 : 0)) & 255];
        const float k = glow * (b->skin == SKIN_XRAY ? 1.3f : 1.0f);
        const int x = (int)sx, y = (int)sy;
        add_at(b, x, y, c[0] * k, c[1] * k, c[2] * k);
        add_at(b, x + 1, y, c[0] * k * 0.45f, c[1] * k * 0.45f, c[2] * k * 0.45f);
        add_at(b, x - 1, y, c[0] * k * 0.45f, c[1] * k * 0.45f, c[2] * k * 0.45f);
        add_at(b, x, y + 1, c[0] * k * 0.45f, c[1] * k * 0.45f, c[2] * k * 0.45f);
        add_at(b, x, y - 1, c[0] * k * 0.45f, c[1] * k * 0.45f, c[2] * k * 0.45f);
        if (x > 1 && y > 1 && x < RES - 2 && y < RES - 2) {
            grow_box(b, x - 1, y - 1, x + 1, y + 1);
        }
    }
}

static void render_sparkles(butterfly_t *b)
{
    if (b->skin != SKIN_GLASS || b->wing_alpha < 0.3f) {
        return;
    }
    for (int i = 0; i < SPARKLE_COUNT; ++i) {
        const particle_t *p = &b->parts[i * 31 % PART_COUNT];
        const float tw = powf(fmaxf(0.0f, sinf(b->tick * 0.09f + b->spark_phase[i])), 8.0f);
        if (tw < 0.03f) {
            continue;
        }
        float sx, sy;
        if (!project(wing_point(&b->pose, p->side, p->a, p->b), &sx, &sy)) {
            continue;
        }
        const float br = tw * b->wing_alpha * 255.0f;
        const int len = 3 + (int)(tw * 7.0f);
        const int x = (int)sx, y = (int)sy;
        for (int d = -len; d <= len; ++d) {
            const float f = 1.0f - fabsf((float)d) / (len + 1);
            const float w = f * f * br;
            add_at(b, x + d, y, w, w * 0.95f, w);
            add_at(b, x, y + d, w, w * 0.95f, w);
        }
    }
}

static void render_dust(butterfly_t *b)
{
    for (int i = 0; i < DUST_COUNT; ++i) {
        const dust_t *d = &b->dust[i];
        float sx, sy;
        if (!project(V(d->x, d->y, d->z), &sx, &sy)) {
            continue;
        }
        const float tw = 0.5f + 0.5f * sinf(b->tick * 0.07f + i * 1.7f);
        float r, g, bl;
        switch (b->skin) {
        case SKIN_GLASS: r = 120; g = 95; bl = 80; break;
        case SKIN_XRAY: r = 40; g = 80; bl = 130; break;
        default: r = 110; g = 50; bl = 120; break;
        }
        add_at(b, (int)sx, (int)sy, r * tw, g * tw, bl * tw);
    }
}

/* Quarter-resolution bloom over the butterfly's bounding box. */
static void glow_pass(butterfly_t *b, int strength_q8)
{
    if (b->bx1 < b->bx0) {
        return;
    }
    const int x0 = b->bx0 - 28 < 0 ? 0 : b->bx0 - 28, y0 = b->by0 - 28 < 0 ? 0 : b->by0 - 28;
    const int x1 = b->bx1 + 28 >= RES ? RES - 1 : b->bx1 + 28;
    const int y1 = b->by1 + 28 >= RES ? RES - 1 : b->by1 + 28;
    const int gx0 = x0 / GQ, gy0 = y0 / GQ, gx1 = x1 / GQ, gy1 = y1 / GQ;
    uint16_t *g = b->glow, *t = b->glow_tmp;
    memset(g, 0, sizeof(uint16_t) * GRES * GRES * 3);
    for (int gy = gy0; gy <= gy1; ++gy) {
        for (int gx = gx0; gx <= gx1; ++gx) {
            const uint8_t *p = b->frame + ((size_t)(gy * GQ + 1) * RES + gx * GQ + 1) * 3;
            const uint8_t *q = b->frame + ((size_t)(gy * GQ + 2) * RES + gx * GQ + 2) * 3;
            uint16_t *o = g + ((size_t)gy * GRES + gx) * 3;
            o[0] = (uint16_t)(p[0] + q[0]);
            o[1] = (uint16_t)(p[1] + q[1]);
            o[2] = (uint16_t)(p[2] + q[2]);
        }
    }
    for (int pass = 0; pass < 2; ++pass) {
        /* horizontal: g -> t */
        for (int gy = gy0; gy <= gy1; ++gy) {
            for (int c = 0; c < 3; ++c) {
                for (int gx = gx0; gx <= gx1; ++gx) {
                    int s = 0;
                    for (int k = -2; k <= 2; ++k) {
                        const int xx = gx + k;
                        if (xx >= gx0 && xx <= gx1) {
                            s += g[((size_t)gy * GRES + xx) * 3 + c];
                        }
                    }
                    t[((size_t)gy * GRES + gx) * 3 + c] = (uint16_t)(s / 5);
                }
            }
        }
        /* vertical: t -> g */
        for (int gx = gx0; gx <= gx1; ++gx) {
            for (int c = 0; c < 3; ++c) {
                for (int gy = gy0; gy <= gy1; ++gy) {
                    int s = 0;
                    for (int k = -2; k <= 2; ++k) {
                        const int yy = gy + k;
                        if (yy >= gy0 && yy <= gy1) {
                            s += t[((size_t)yy * GRES + gx) * 3 + c];
                        }
                    }
                    g[((size_t)gy * GRES + gx) * 3 + c] = (uint16_t)(s / 5);
                }
            }
        }
    }
    for (int y = y0; y <= y1; ++y) {
        const float fy = (y - 1.5f) / GQ;
        int iy = (int)floorf(fy);
        int wy = (int)((fy - iy) * 256.0f);
        if (iy < gy0) {
            iy = gy0;
            wy = 0;
        }
        if (iy >= gy1) {
            iy = gy1 - 1 < gy0 ? gy0 : gy1 - 1;
            wy = 256;
        }
        const uint16_t *r0 = g + (size_t)iy * GRES * 3;
        const uint16_t *r1 = g + (size_t)(iy + 1 < GRES ? iy + 1 : iy) * GRES * 3;
        uint8_t *px = b->frame + ((size_t)y * RES + x0) * 3;
        for (int x = x0; x <= x1; ++x, px += 3) {
            const int ix = b->gx_tab[x], wx = b->gw_tab[x];
            const uint16_t *a0 = r0 + ix * 3, *a1 = r1 + ix * 3;
            int add[3];
            for (int c = 0; c < 3; ++c) {
                const int top = a0[c] * (256 - wx) + a0[c + 3] * wx;
                const int bot = a1[c] * (256 - wx) + a1[c + 3] * wx;
                const int v = (top * (256 - wy) + bot * wy) >> 16;
                add[c] = (v * strength_q8) >> 9;
            }
            add_px(px, add[0], add[1], add[2]);
        }
    }
}

/* ----------------------------------------------------- look overlays */

static void xray_background(butterfly_t *b)
{
    for (int y = 0; y < RES; ++y) {
        uint8_t *row = b->frame + (size_t)y * RES * 3;
        if (y < 280) {
            memset(row, 0, RES * 3);
            continue;
        }
        const float t = powf((y - 280) / 200.0f, 1.6f);
        const uint8_t r = (uint8_t)(10 * t), g = (uint8_t)(18 * t), bl = (uint8_t)(26 * t);
        for (int x = 0; x < RES; ++x) {
            row[x * 3] = r;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = bl;
        }
    }
}

static void xray_sphere(butterfly_t *b)
{
    const v3 c = b->pose.o;
    const float R = 1.05f;
    for (int k = 0; k < 3; ++k) {
        const float tilt = 0.5f + k * 0.9f;
        const float yaw = b->tick * (0.006f + 0.003f * k) + k * 2.1f;
        const float ct = cosf(tilt), st = sinf(tilt), cy = cosf(yaw), sy = sinf(yaw);
        float px = 0, py = 0;
        bool have = false;
        for (int i = 0; i <= 64; ++i) {
            const float a = i * 6.2832f / 64.0f;
            v3 q = V(cosf(a), 0.0f, sinf(a));
            q = V(q.x, -q.z * st, q.z * ct);
            q = rot_y(q, cy, sy);
            const v3 w = vadd(c, vscale(q, R));
            float sx, sy2;
            if (!project(w, &sx, &sy2)) {
                have = false;
                continue;
            }
            const float front = 0.45f + 0.55f * clampf(-q.z, 0.0f, 1.0f);
            if (have) {
                line_add(b, px, py, sx, sy2, 70 * front, 80 * front, 95 * front);
            }
            if ((i % 16) == 5) {
                add_at(b, (int)sx, (int)sy2, 160 * front, 170 * front, 190 * front);
            }
            px = sx;
            py = sy2;
            have = true;
        }
    }
}

static void xray_hud(butterfly_t *b)
{
    float cx[TRACK_COUNT] = {0}, cy[TRACK_COUNT] = {0};
    bool ok[TRACK_COUNT] = {false};
    /* inset thumbnails first, so they show the clean picture */
    uint8_t thumb[28 * 28 * 3];
    for (int k = 0; k < TRACK_COUNT; ++k) {
        const particle_t *p = &b->parts[b->tracks[k].part];
        ok[k] = b->wing_alpha > 0.5f && project(wing_point(&b->pose, p->side, p->a, p->b), &cx[k], &cy[k]);
        if (!ok[k]) {
            continue;
        }
        const int sx0 = (int)cx[k] - 28, sy0 = (int)cy[k] - 28;
        if (sx0 < 0 || sy0 < 0 || sx0 + 56 > RES || sy0 + 56 > RES) {
            continue;
        }
        for (int y = 0; y < 28; ++y) {
            for (int x = 0; x < 28; ++x) {
                const uint8_t *s = b->frame + ((size_t)(sy0 + y * 2) * RES + sx0 + x * 2) * 3;
                for (int c = 0; c < 3; ++c) {
                    thumb[(y * 28 + x) * 3 + c] =
                        (uint8_t)((s[c] + s[c + 3] + s[RES * 3 + c] + s[RES * 3 + c + 3]) >> 2);
                }
            }
        }
        const int tx = 78 + k * 34, ty = 390;
        for (int y = 0; y < 28; ++y) {
            memcpy(b->frame + ((size_t)(ty + y) * RES + tx) * 3, thumb + y * 28 * 3, 28 * 3);
        }
        rect_outline(b, tx - 1, ty - 1, tx + 28, ty + 28, 120, 140, 160);
    }
    for (int k = 0; k < TRACK_COUNT; ++k) {
        if (!ok[k]) {
            continue;
        }
        const int half = b->tracks[k].size / 2;
        const int x0 = (int)cx[k] - half, y0 = (int)cy[k] - half;
        rect_outline(b, x0, y0, x0 + half * 2, y0 + half * 2, 215, 225, 235);
        add_at(b, (int)cx[k], (int)cy[k], 255, 255, 255);
        char label[16] = "SECTION ";
        fmt_num(label + 8, b->tracks[k].label, 2);
        const int w = text_width(label, 1);
        rect_darken(b, x0, y0 - 11, x0 + w + 4, y0 - 1, 40);
        draw_text(b, x0 + 2, y0 - 9, label, 1, 235, 240, 245, 1.0f);
        if (k > 0 && ok[k - 1]) {
            line_add(b, cx[k - 1], cy[k - 1], cx[k], cy[k], 90, 100, 115);
        }
    }
    char line[24] = "TRACK 00 ";
    fmt_num(line + 9, (b->tick / 3) % 100000, 5);
    draw_text(b, 70, 62, line, 1, 200, 210, 220, 0.9f);
    char yawtxt[24] = "YAW ";
    fmt_num(yawtxt + 4, (unsigned)((int)(b->yaw * 57.3f) % 360 + 360) % 360, 3);
    draw_text(b, 70, 72, yawtxt, 1, 200, 210, 220, 0.9f);
    draw_text(b, RES - 70 - text_width("SCANNING", 1), 418, "SCANNING", 1, 200, 210, 220,
              0.6f + 0.4f * ((b->tick / 15) & 1));
}

static void holo_glitch(butterfly_t *b)
{
    if (b->bx1 < b->bx0) {
        return;
    }
    const int x0 = b->bx0 < 8 ? 0 : b->bx0 - 8, x1 = b->bx1 + 8 >= RES ? RES - 1 : b->bx1 + 8;
    const int y0 = b->by0 < 8 ? 0 : b->by0 - 8, y1 = b->by1 + 8 >= RES ? RES - 1 : b->by1 + 8;
    const bool burst = (rnd(b) % 100) < 9;
    const int split = burst ? 5 : 2;
    for (int y = y0; y <= y1; ++y) {
        uint8_t *row = b->frame + (size_t)y * RES * 3;
        for (int x = x0; x <= x1 - split; ++x) {
            row[x * 3] = row[(x + split) * 3];
        }
        for (int x = x1; x >= x0 + split; --x) {
            row[x * 3 + 2] = row[(x - split) * 3 + 2];
        }
    }
    if (burst) {
        const int bands = 2 + (int)(rnd(b) % 4);
        for (int k = 0; k < bands; ++k) {
            const int by = y0 + (int)(rnd(b) % (uint32_t)(y1 - y0 + 1));
            const int h = 2 + (int)(rnd(b) % 8);
            const int shift = (int)(rnd(b) % 33) - 16;
            if (abs(shift) >= x1 - x0) {
                continue;
            }
            for (int y = by; y < by + h && y <= y1; ++y) {
                uint8_t *row = b->frame + (size_t)y * RES * 3;
                if (shift > 0) {
                    memmove(row + (x0 + shift) * 3, row + x0 * 3, (size_t)(x1 - x0 + 1 - shift) * 3);
                } else if (shift < 0) {
                    memmove(row + x0 * 3, row + (x0 - shift) * 3, (size_t)(x1 - x0 + 1 + shift) * 3);
                }
            }
        }
    }
    for (int i = 0; i < 260; ++i) {
        const int x = x0 + (int)(rnd(b) % (uint32_t)(x1 - x0 + 1));
        const int y = y0 + (int)(rnd(b) % (uint32_t)(y1 - y0 + 1));
        const uint8_t *c = b->base_pal[SKIN_HOLO][rnd(b) & 255];
        const float k = (float)(rnd(b) % 60) / 255.0f;
        add_at(b, x, y, c[0] * k, c[1] * k, c[2] * k);
    }
}

static void holo_tags(butterfly_t *b)
{
    const uint32_t cycle = b->tick % 150;
    if (cycle >= 55 || b->wing_alpha < 0.5f) {
        return;
    }
    if (cycle == 0) {
        for (int k = 0; k < TAG_COUNT; ++k) {
            b->tags[k] = (uint16_t)(rnd(b) % PART_COUNT);
        }
    }
    float px = 0, py = 0;
    for (int k = 0; k < TAG_COUNT; ++k) {
        if ((int)cycle < k * 3) {
            break;
        }
        const particle_t *p = &b->parts[b->tags[k]];
        float sx, sy;
        if (!project(wing_point(&b->pose, p->side, p->a, p->b), &sx, &sy)) {
            continue;
        }
        if (k > 0) {
            line_add(b, px, py, sx, sy, 40, 110, 200);
        }
        px = sx;
        py = sy;
        rect_outline(b, (int)sx - 4, (int)sy - 4, (int)sx + 4, (int)sy + 4, 230, 40, 60);
        char t[20] = "x: ";
        fmt_num(t + 3, (unsigned)clampf(sx, 0, 999), 3);
        memcpy(t + 6, " y: ", 4);
        fmt_num(t + 10, (unsigned)clampf(sy, 0, 999), 3);
        draw_text(b, (int)sx + 8, (int)sy - 3, t, 1, 240, 240, 250, 0.95f);
    }
}

static void skin_label(butterfly_t *b)
{
    if (!b->label_timer) {
        return;
    }
    static const char *NAMES[SKIN_COUNT] = {"GLASS", "X-RAY", "HOLO"};
    const float a = fminf(1.0f, b->label_timer / 15.0f);
    const char *s = NAMES[b->skin];
    draw_text(b, RES / 2 - text_width(s, 2) / 2, 398, s, 2, 235, 235, 245, a * 0.9f);
}

/* ---------------------------------------------------------- public API */

butterfly_t *butterfly_create(uint32_t seed)
{
    butterfly_t *b = calloc(1, sizeof(*b));
    if (!b) {
        return NULL;
    }
    b->rng = seed ? seed : 0x2545f491U;
    b->frame = malloc(NPIX * 3);
    b->glow = malloc(sizeof(uint16_t) * GRES * GRES * 3);
    b->glow_tmp = malloc(sizeof(uint16_t) * GRES * GRES * 3);
    b->parts = calloc(PART_COUNT, sizeof(particle_t));
    bool ok = b->frame && b->glow && b->glow_tmp && b->parts;
    for (int s = 0; s < SKIN_COUNT && ok; ++s) {
        b->val[s] = malloc(TW * TH);
        b->idx[s] = malloc(TW * TH);
        ok = b->val[s] && b->idx[s];
    }
    if (!ok || !bake_wings(b)) {
        butterfly_destroy(b);
        return NULL;
    }
    build_static_palettes(b);
    build_holo_palette(b);
    for (int x = 0; x < RES; ++x) {
        const float fx = (x - 1.5f) / GQ;
        int ix = (int)floorf(fx);
        int w = (int)((fx - ix) * 256.0f);
        if (ix < 0) {
            ix = 0;
            w = 0;
        }
        if (ix >= GRES - 1) {
            ix = GRES - 2;
            w = 255;
        }
        b->gx_tab[x] = (int16_t)ix;
        b->gw_tab[x] = (uint8_t)(w > 255 ? 255 : w);
    }
    for (int i = 0; i < SPARKLE_COUNT; ++i) {
        b->spark_phase[i] = frand(b, 0.0f, 6.2832f);
    }
    for (int i = 0; i < DUST_COUNT; ++i) {
        b->dust[i] = (dust_t){frand(b, -1.6f, 1.6f), frand(b, -1.5f, 1.5f), frand(b, 2.6f, 4.6f),
                              frand(b, 0.0015f, 0.004f)};
    }
    for (int k = 0; k < TRACK_COUNT; ++k) {
        b->tracks[k] = (track_t){(uint16_t)(rnd(b) % PART_COUNT), (uint8_t)(40 + rnd(b) % 34),
                                 (uint8_t)(10 + rnd(b) % 90)};
    }
    b->yaw = 0.6f;
    b->pitch = 0.18f;
    b->vyaw = AUTO_SPIN;
    b->wing_alpha = 1.0f;
    build_pose(b);
    return b;
}

void butterfly_destroy(butterfly_t *b)
{
    if (!b) {
        return;
    }
    free(b->frame);
    free(b->glow);
    free(b->glow_tmp);
    free(b->parts);
    for (int s = 0; s < SKIN_COUNT; ++s) {
        free(b->val[s]);
        free(b->idx[s]);
    }
    free(b);
}

void butterfly_update(butterfly_t *b)
{
    if (!b) {
        return;
    }
    b->tick++;
    const float t = b->tick / 30.0f;
    b->flap += 0.20f + 0.04f * sinf(t * 0.7f);
    if (!b->touch || b->pmode == P_SWARM) {
        b->vyaw += (AUTO_SPIN - b->vyaw) * 0.03f;
        b->yaw += b->vyaw;
        b->pitch += (0.18f + 0.08f * sinf(t * 0.6f) - b->pitch) * 0.04f;
    }
    if (b->yaw > 6.2832f) b->yaw -= 6.2832f;
    if (b->yaw < 0.0f) b->yaw += 6.2832f;
    build_pose(b);

    if (b->skin_pending && b->ptimer >= SKIN_SWAP_AT) {
        b->skin = b->next_skin;
        b->skin_pending = false;
        b->label_timer = LABEL_TICKS;
    }
    update_particles(b);
    if (b->label_timer) {
        b->label_timer--;
    }
    if (b->skin == SKIN_HOLO) {
        build_holo_palette(b);
    }
    for (int i = 0; i < DUST_COUNT; ++i) {
        dust_t *d = &b->dust[i];
        d->y += d->v;
        d->x += 0.002f * sinf(t * 0.8f + i);
        if (d->y > 1.6f) {
            d->y = -1.6f;
            d->x = frand(b, -1.6f, 1.6f);
        }
    }
    if (b->tick % 50 == 0) {
        track_t *tr = &b->tracks[(b->tick / 50) % TRACK_COUNT];
        tr->part = (uint16_t)(rnd(b) % PART_COUNT);
        tr->size = (uint8_t)(40 + rnd(b) % 34);
        tr->label = (uint8_t)(10 + rnd(b) % 90);
    }
}

void butterfly_render(butterfly_t *b)
{
    if (!b) {
        return;
    }
    if (b->skin == SKIN_XRAY) {
        xray_background(b);
    } else {
        memset(b->frame, 0, NPIX * 3);
    }
    b->bx0 = b->by0 = RES;
    b->bx1 = b->by1 = -1;

    /* far wing, body, near wing (wings are additive; the body is not) */
    const v3 c0 = wing_point(&b->pose, 0, -0.1f, 0.5f), c1 = wing_point(&b->pose, 1, -0.1f, 0.5f);
    const int far = c0.z > c1.z ? 0 : 1;
    if (b->wing_alpha > 0.01f) {
        wing_palette(b, far, 0);
        wing_palette(b, 1 - far, 1);
        render_wing(b, far, 0);
        render_body(b);
        render_wing(b, 1 - far, 1);
    }
    render_particles(b);
    render_sparkles(b);
    render_dust(b);

    static const int GLOW[SKIN_COUNT] = {150, 260, 210};
    glow_pass(b, GLOW[b->skin]);

    if (b->skin == SKIN_XRAY) {
        xray_sphere(b);
        xray_hud(b);
    } else if (b->skin == SKIN_HOLO) {
        holo_glitch(b);
        holo_tags(b);
    }
    skin_label(b);
}

static inline uint16_t pack565(const uint8_t *c, int d)
{
    int r = c[0] + d, g = c[1] + (d >> 1), b = c[2] + d;
    r = r > 255 ? 255 : r;
    g = g > 255 ? 255 : g;
    b = b > 255 ? 255 : b;
    return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

void butterfly_blit(const butterfly_t *b, uint16_t *fb, size_t stride)
{
    static const uint8_t bayer[4][4] = {{0, 4, 1, 5}, {6, 2, 7, 3}, {1, 5, 0, 4}, {7, 3, 6, 2}};
    if (!b || !fb) {
        return;
    }
    for (int y = 0; y < RES; ++y) {
        const uint8_t *src = b->frame + (size_t)y * RES * 3;
        const uint8_t *d = bayer[y & 3];
        uint16_t *row = fb + (size_t)y * stride;
        for (int x = 0; x < RES; ++x, src += 3) {
            /* keep true black black: no dither on empty pixels */
            row[x] = (src[0] | src[1] | src[2]) ? pack565(src, d[x & 3]) : 0;
        }
    }
}

void butterfly_set_touch(butterfly_t *b, bool active, float sx, float sy)
{
    if (!b) {
        return;
    }
    if (!active) {
        if (b->touch && b->pmode == P_SWARM) {
            b->pmode = P_REFORM;
            b->ptimer = 0;
        }
        b->touch = false;
        return;
    }
    b->swarm_x = sx;
    b->swarm_y = sy;
    if (b->touch && b->pmode != P_SWARM) {
        const float dx = sx - b->lastx, dy = sy - b->lasty;
        b->yaw += dx * 5.0f;
        b->vyaw = clampf(b->vyaw * 0.5f + dx * 2.5f, -0.4f, 0.4f);
        b->pitch = clampf(b->pitch + dy * 3.0f, -0.9f, 1.2f);
    } else if (!b->touch) {
        b->vyaw = 0.0f;
    }
    b->touch = true;
    b->lastx = sx;
    b->lasty = sy;
}

void butterfly_long_press(butterfly_t *b)
{
    if (!b || !b->touch || b->pmode == P_SWARM) {
        return;
    }
    particles_start(b, P_SWARM, 1.6f);
}

void butterfly_next_skin(butterfly_t *b)
{
    if (!b || b->pmode == P_SWARM || b->skin_pending) {
        return;
    }
    b->next_skin = (uint8_t)((b->skin + 1) % SKIN_COUNT);
    b->skin_pending = true;
    b->pdur = SKIN_BURST_TICKS;
    particles_start(b, P_BURST, 1.0f);
}

butterfly_stats_t butterfly_stats(const butterfly_t *b)
{
    butterfly_stats_t s = {0};
    if (b) {
        s.tick = b->tick;
        s.skin = b->skin;
        s.touch = b->touch;
        s.swarm = b->pmode == P_SWARM;
        s.particles = b->pmode == P_IDLE ? 0 : PART_COUNT;
    }
    return s;
}
