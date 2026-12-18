"""Cut the GPT goldfish into an RGBA sprite for the Goldfish-on-Ice scene.

usage: cut_icefish_sprite.py <fish RGBA image> <sprite png> <preview png> <background image> <sprite width>
"""
import sys, numpy as np
from PIL import Image
src, out, prev, bgp, tw = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])
rgba = np.asarray(Image.open(src).convert('RGBA')).astype(np.float32)
rgb, a = rgba[..., :3], rgba[..., 3] / 255.0
a = np.clip((a - 0.12) / 0.2, 0, 1) * (a >= 0.12) * np.where(a > 0.32, a, 1)  # kill haze, keep matte
a = np.where(rgba[..., 3] > 82, rgba[..., 3] / 255.0, a)
sat = rgb.max(2) - rgb.min(2)
def dil(m, n):
    for _ in range(n):
        m = m | np.roll(m,1,0) | np.roll(m,-1,0) | np.roll(m,1,1) | np.roll(m,-1,1)
    return m
def ero(m, n): return ~dil(~m, n)
core = (sat > 90) & (a > 0.5)
# largest blob ~ body; close it so the pale belly and eye are included
body = ero(dil(core, 18), 18)
# keep only the front part as "body": the tail fan is saturated near its root too
H, W = a.shape
xs = np.arange(W)[None, :]
body &= xs < 700
body = dil(body, 2)
pale = np.clip(0.42 + sat / 110.0, 0, 1)
soft = body.astype(np.float32)
for _ in range(6):  # feather the body edge
    soft = (soft + np.roll(soft,1,0) + np.roll(soft,-1,0) + np.roll(soft,1,1) + np.roll(soft,-1,1)) / 5
a2 = a * (soft + (1 - soft) * pale)
ys, xs2 = np.where(a2 > 0.03)
x0, x1, y0, y1 = max(xs2.min()-4,0), min(xs2.max()+5,W), max(ys.min()-4,0), min(ys.max()+5,H)
print('bbox', x0, x1, y0, y1, 'body cols', np.where(body.any(0))[0][[0,-1]])
o = np.dstack([rgb, a2 * 255]).clip(0, 255).astype(np.uint8)[y0:y1, x0:x1]
# premultiply-safe: zero colour where fully transparent
o[o[..., 3] == 0, :3] = 0
spr = Image.fromarray(o, 'RGBA')
spr = spr.resize((tw, round(tw * spr.height / spr.width)), Image.LANCZOS)
spr.save(out, optimize=True); print('sprite', spr.size)
bgim = Image.open(bgp).convert('RGB')
w, h = bgim.size; m = min(w, h)
bgim = bgim.crop(((w-m)//2, (h-m)//2, (w-m)//2+m, (h-m)//2+m)).resize((480, 480)).convert('RGBA')
s2 = spr.resize((190, round(190 * spr.height / spr.width)), Image.LANCZOS)
bgim.alpha_composite(s2, (40, 90))
s3 = s2.resize((int(190*0.72), int(s2.height*0.72)), Image.LANCZOS).transpose(Image.FLIP_LEFT_RIGHT)
bgim.alpha_composite(s3, (280, 300))
big = bgim.resize((960, 960), Image.LANCZOS)
big.convert('RGB').save(prev)
