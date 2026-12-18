#!/usr/bin/env python3
"""Build the Goldfish-on-Ice assets from a reference picture.

Crops a square from the picture, cuts out one goldfish as an RGBA sprite,
paints all goldfish out of the background, and writes a C header with the
background as dithered RGB565 (480x480) and the sprite as RGB565 + alpha.

usage: make_icefish_assets.py <reference image> <output header> [preview dir] [background image] [fish sprite]

With a background image (any square picture without fish), that picture is
used as the background instead of the painted-out reference. With a fish
sprite (RGBA PNG, head toward -x), that fish is used instead of the one cut
from the reference. The shipped build uses both: the GPT background and
tools/icefish_sprite.png (a GPT goldfish cut by tools/cut_icefish_sprite.py),
so nothing from the reference picture ends up in the firmware.
"""
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

CROP = (0, 560, 921, 1481)  # square region of the 921x2000 picture
OUT = 480
FISH_BOX = (262, 30, 452, 156)  # the big goldfish, in 480 coordinates


def orange_score(rgb):
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    # Goldfish are red/orange: red well above both green and blue. Cream
    # stars (red ~ green) and the white/blue water score low.
    return np.minimum(r - b, (r - g) * 1.4)


def fill_holes(mask):
    """Binary mask -> mask with enclosed holes filled (grow the outside)."""
    free = ~np.pad(mask, 1)
    out = np.zeros_like(free)
    out[0, :] = out[-1, :] = out[:, 0] = out[:, -1] = True
    out &= free
    while True:
        grown = out.copy()
        grown[1:] |= out[:-1]
        grown[:-1] |= out[1:]
        grown[:, 1:] |= out[:, :-1]
        grown[:, :-1] |= out[:, 1:]
        grown &= free
        if (grown == out).all():
            break
        out = grown
    return ~out[1:-1, 1:-1]


def dilate(mask, r):
    im = Image.fromarray(mask.astype(np.uint8) * 255)
    return np.array(im.filter(ImageFilter.MaxFilter(2 * r + 1))) > 0


def inpaint(img, mask, iters=400):
    """Fill masked pixels by multi-scale diffusion from their surroundings."""
    img = img.copy()
    if mask.shape[0] > 24:
        small = Image.fromarray(np.clip(img, 0, 255).astype(np.uint8)).resize(
            (mask.shape[1] // 2, mask.shape[0] // 2), Image.BILINEAR)
        smask = np.array(Image.fromarray(mask.astype(np.uint8) * 255).resize(
            (mask.shape[1] // 2, mask.shape[0] // 2), Image.NEAREST)) > 0
        smask = dilate(smask, 1)
        coarse = inpaint(np.array(small).astype(np.float32), smask, iters)
        up = np.array(Image.fromarray(np.clip(coarse, 0, 255).astype(np.uint8)).resize(
            (mask.shape[1], mask.shape[0]), Image.BILINEAR)).astype(np.float32)
        img[mask] = up[mask]
    for _ in range(iters // 8 + 20):
        p = np.pad(img, ((1, 1), (1, 1), (0, 0)), mode="edge")
        avg = (p[:-2, 1:-1] + p[2:, 1:-1] + p[1:-1, :-2] + p[1:-1, 2:]) * 0.25
        img[mask] = avg[mask]
    return img


def to565_dither(img):
    """Floyd-Steinberg dither float RGB (0..255) to RGB565 words."""
    img = img.astype(np.float32).copy()
    h, w, _ = img.shape
    out = np.zeros((h, w), np.uint16)
    levels = np.array([31.0, 63.0, 31.0])
    for y in range(h):
        row = img[y]
        for x in range(w):
            old = np.clip(row[x], 0, 255)
            q = np.round(old / 255.0 * levels)
            new = q / levels * 255.0
            err = old - new
            out[y, x] = (int(q[0]) << 11) | (int(q[1]) << 5) | int(q[2])
            if x + 1 < w:
                row[x + 1] += err * (7 / 16)
            if y + 1 < h:
                nxt = img[y + 1]
                if x > 0:
                    nxt[x - 1] += err * (3 / 16)
                nxt[x] += err * (5 / 16)
                if x + 1 < w:
                    nxt[x + 1] += err * (1 / 16)
    return out


FISH_W = 210  # on-screen width of the big fish, in pixels


def main():
    src, header = sys.argv[1], sys.argv[2]
    preview = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else None
    bg_file = sys.argv[4] if len(sys.argv) > 4 and sys.argv[4] else None
    fish_file = sys.argv[5] if len(sys.argv) > 5 else None
    pic = Image.open(src).convert("RGB").crop(CROP).resize((OUT, OUT), Image.LANCZOS)
    rgb = np.array(pic).astype(np.float32)

    score = orange_score(rgb)
    solid = score > 55
    fishmask = dilate(fill_holes(solid), 1) | (score > 22)
    fishmask = dilate(fishmask, 3)
    # Faint pink traces of the blurred fish, away from the cream stars.
    fishmask |= dilate((score > 9) & (rgb[..., 2] < 235) & (rgb[..., 1] - rgb[..., 2] < 18), 2)
    bg = inpaint(rgb, fishmask)

    # Sprite: alpha from how orange a pixel is, holes (eye) filled solid.
    x0, y0, x1, y1 = FISH_BOX
    c = rgb[y0:y1, x0:x1]
    b = bg[y0:y1, x0:x1]
    sc = orange_score(c)
    a = np.clip((sc - 14) / 70.0, 0, 1)
    inner = fill_holes(sc > 55)
    inner_soft = np.array(Image.fromarray(inner.astype(np.uint8) * 255).filter(
        ImageFilter.GaussianBlur(0.8))).astype(np.float32) / 255
    a = np.maximum(a, inner_soft)
    # Keep only the fish itself (largest blob): drop stray orange specks.
    a[:, :4] = 0
    a = np.where(a < 0.06, 0, a)
    ae = np.maximum(a, 1e-3)[..., None]
    fg = np.clip((c - (1 - ae) * b) / ae, 0, 255)
    fg = np.where(a[..., None] > 0.02, fg, 0)

    if fish_file:
        # A ready-made RGBA fish (head toward -x), e.g. tools/icefish_sprite.png
        # cut by tools/cut_icefish_sprite.py. Resize premultiplied so the
        # transparent surroundings do not bleed dark fringes into the edges.
        spr = np.asarray(Image.open(fish_file).convert("RGBA")).astype(np.float32)
        sa = spr[..., 3:] / 255.0
        pm = np.concatenate([spr[..., :3] * sa, spr[..., 3:]], axis=2)
        fw = FISH_W
        fh = round(fw * pm.shape[0] / pm.shape[1])
        pm = np.stack([np.asarray(Image.fromarray(pm[..., k]).resize((fw, fh), Image.LANCZOS))
                       for k in range(4)], axis=2)
        a = np.clip(pm[..., 3] / 255.0, 0, 1)
        a = np.where(a < 0.02, 0, a)
        ae = np.maximum(a, 1e-3)[..., None]
        fg = np.where(a[..., None] > 0, np.clip(pm[..., :3] / ae, 0, 255), 0)

    if bg_file:
        other = Image.open(bg_file).convert("RGB")
        side = min(other.size)
        left, top = (other.size[0] - side) // 2, (other.size[1] - side) // 2
        other = other.crop((left, top, left + side, top + side)).resize((OUT, OUT), Image.LANCZOS)
        bg = np.array(other).astype(np.float32)

    with open(header, "w") as f:
        f.write("// Generated by tools/make_icefish_assets.py - do not edit.\n#pragma once\n#include <stdint.h>\n\n")
        f.write(f"#define ICE_BG_W {OUT}\n#define ICE_BG_H {OUT}\n")
        words = to565_dither(bg)
        f.write("static const uint16_t ICE_BG[%d] = {\n" % (OUT * OUT))
        flat = words.reshape(-1)
        for i in range(0, flat.size, 16):
            f.write("    " + ", ".join("0x%04x" % v for v in flat[i:i + 16]) + ",\n")
        f.write("};\n\n")
        h, w = a.shape
        f.write(f"#define ICE_FISH_W {w}\n#define ICE_FISH_H {h}\n")
        f.write("/* RGB888 + alpha, head toward -x. */\n")
        f.write("static const uint8_t ICE_FISH[%d] = {\n" % (w * h * 4))
        vals = np.concatenate([fg, (a * 255)[..., None]], axis=2).round().astype(np.uint8).reshape(-1)
        for i in range(0, vals.size, 24):
            f.write("    " + ", ".join(str(v) for v in vals[i:i + 24]) + ",\n")
        f.write("};\n")

    if preview:
        Image.fromarray(np.clip(bg, 0, 255).astype(np.uint8)).save(f"{preview}/bg.png")
        Image.fromarray(fishmask.astype(np.uint8) * 255).save(f"{preview}/mask.png")
        spr = np.concatenate([fg, (a * 255)[..., None]], axis=2).astype(np.uint8)
        Image.fromarray(spr, "RGBA").resize((w * 3, h * 3), Image.NEAREST).save(f"{preview}/fish.png")


if __name__ == "__main__":
    main()
