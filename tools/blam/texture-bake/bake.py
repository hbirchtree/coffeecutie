#!/usr/bin/env python3
"""Bakes extra textures for the player's own maps into one sidecar.

Reads the maps through VoltaInfo. Kinds of image, each optional per bitmap:

  height  environment shaders: a bump map's height integrated from its normals,
          the two detail maps of a blended shader from their brightness.
          R = height, G = sqrt of the cone ratio over cone_max (cone stepping)
  normal  model shaders (soso): normals for the base map, from DeepBump when
          --deepbump names its ONNX model, else from brightness. RG = x, y
          with +y along +v (texture rows downward)
  surface model shaders: hand-set skin parameters from materials.json "surface",
          a 2x2 RG8 image: (scatter r, g), (scatter b, strength / 2),
          (sheen, log2 sheen power / 7), (wrap, unused)
  mask    model shaders whose "surface" asks for one: R = flesh, G = thin
          flesh that lets light through

Per-bitmap overrides come from a JSON file (see materials.json), keyed by tag
path or a * wildcard. All images of one kind are the same size, base level only:

    'BXTP' u32 version f32 cone_max u32 count
    count x { u16 name_len, name (utf-8), u8 kinds,
              kinds x { u8 kind, u16 width, u16 height, width*height*2 bytes } }

Needs numpy and Pillow; onnxruntime for DeepBump.
"""
import argparse
import fnmatch
import json
import os
import re
import shlex
import struct
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image, ImageDraw

CONE_RADIUS = 24  # texels searched around each texel; cones are clamped to it
KIND_HEIGHT = 1
KIND_NORMAL = 2
KIND_SURFACE = 3
KIND_MASK = 4
# Self-illumination in the multipurpose map, the same on every version
GLOW_CHANNEL = 1
REFLECT_CHANNEL = {"xbox": 0}  # blue elsewhere


def step(lo, hi, x):
    t = np.clip((x - lo) / (hi - lo), 0, 1)
    return t * t * (3 - 2 * t)


def skin_mask(rgba, size, cfg):
    """Human skin: warm and more saturated than cloth, plates or eyes, less
    than blood, lighter than hair. "ears" lists thin spots as ellipses in
    texture space (u, v, radius u, radius v)"""
    rgb = np.stack([blur(rgba[..., c], rgba.shape[0] / 128) for c in range(3)], -1)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    sat = (rgb.max(-1) - rgb.min(-1)) / np.maximum(rgb.max(-1), 0.05)
    lo, lum = cfg.get("min_saturation", 0.2), cfg.get("min_light", 0.2)
    skin = (step(lo - 0.06, lo + 0.06, sat) * (1 - step(0.62, 0.75, sat)) * step(0.0, 0.1, r - g) *
            step(-0.02, 0.03, g - b) * step(lum * 0.7, lum * 1.3, r))
    v, u = np.mgrid[0:size, 0:size] / size
    thin = np.zeros((size, size))
    for eu, ev, ru, rv in cfg.get("ears", []):
        thin = np.maximum(thin, 1 - step(0.6, 1.1, np.hypot((u - eu) / ru, (v - ev) / rv)))
    skin = np.asarray(Image.fromarray(skin.astype(np.float32)).resize((size, size), Image.BOX))
    return (np.clip(np.stack([skin, thin * skin], -1), 0, 1) * 255 + 0.5).astype(np.uint8)


def flesh_mask(rgba, multi, size):
    """Flood flesh, bare muscle included, is warm where cloth is green and armour
    blue; pale bright flesh and whatever the artists made glow is thin"""
    rgb = np.stack([blur(rgba[..., c], rgba.shape[0] / 170) for c in range(3)], -1)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    lum = rgb.mean(-1)
    l = np.maximum(lum, 0.05)
    sat = (rgb.max(-1) - rgb.min(-1)) / np.maximum(rgb.max(-1), 0.05)
    warm = step(-0.06, 0.04, (r - g) / l) * step(0.0, 0.15, (r - b) / l)
    pale = step(0.5, 0.7, lum) * (1 - step(0.35, 0.55, sat))
    flesh = np.maximum(warm, pale) * step(0.06, 0.16, lum)
    thin = pale
    def fit(x):
        return np.asarray(Image.fromarray(x.astype(np.float32)).resize((size, size), Image.BOX))
    flesh, thin = fit(flesh), fit(thin)
    if multi is not None:
        thin = np.maximum(thin, fit(multi[..., GLOW_CHANNEL]) * flesh)
    return (np.clip(np.stack([flesh, thin], -1), 0, 1) * 255 + 0.5).astype(np.uint8)


def hue_mask(rgba, size, cfg):
    """Skin told apart by colour: "hue" in degrees, plus any "boxes" of
    u0, v0, u1, v1 that are too grey for that; "thin" lets light through all of it"""
    rgb = np.stack([blur(rgba[..., c], rgba.shape[0] // 128) for c in range(3)], -1)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    top, span = rgb.max(-1), np.maximum(rgb.max(-1) - rgb.min(-1), 1e-4)
    hue = np.where(top == r, (g - b) / span % 6, np.where(top == g, (b - r) / span + 2, (r - g) / span + 4)) * 60
    lo, hi = cfg["hue"]
    off = np.abs((hue - (lo + hi) / 2 + 180) % 360 - 180) - (hi - lo) / 2
    sat, light = cfg.get("min_saturation", 0.2), cfg.get("min_light", 0.08)
    mask = (1 - step(0, 8, off)) * step(sat * 0.8, sat * 1.2, span / np.maximum(top, 0.05)) * step(light * 0.6, light, top)
    h, w = mask.shape
    v, u = np.mgrid[0:h, 0:w]
    v, u = (v + 0.5) / h, (u + 0.5) / w
    for u0, v0, u1, v1 in cfg.get("boxes", []):
        mask = np.maximum(mask, (u > u0) & (u < u1) & (v > v0) & (v < v1))
    mask = np.asarray(Image.fromarray(mask.astype(np.float32)).resize((size, size), Image.BOX))
    return (np.clip(np.stack([mask, mask * cfg.get("thin", 0.0)], -1), 0, 1) * 255 + 0.5).astype(np.uint8)


def surface_params(cfg):
    """Scatter and sheen as a 2x2 RG8 image"""
    sr, sg, sb = cfg.get("scatter", [0.0, 0.0, 0.0])
    v = [sr, sg, sb, cfg.get("strength", 1.0) / 2,
         cfg.get("sheen", 0.0), np.log2(max(cfg.get("power", 16.0), 1.0)) / 7,
         cfg.get("wrap", 0.5), 0.0]
    return (np.clip(np.array(v, np.float32).reshape(2, 2, 2), 0, 1) * 255 + 0.5).astype(np.uint8)


def volta(cmd, *args):
    out = subprocess.run(shlex.split(cmd) + list(args), capture_output=True, text=True)
    return out.stdout + out.stderr


def parse_senv(text):
    shaders = []
    for block in text.split("=== [senv] ")[1:]:
        def slot(key):
            m = re.search(rf"^\s*{key}\s+(?:scale=(\S+) )?bitmap=(.*?)(?: diffuse_flags=.*)?$", block, re.M)
            if not m or m.group(2).strip() == "<none>":
                return None
            return m.group(2).strip()

        shaders.append({
            "name": block.split(" id=")[0],
            "type": re.search(r"type=(\w+)", block).group(1),
            "primary": slot("primary"),
            "secondary": slot("secondary"),
            "bump": slot("bump"),
        })
    return shaders


def parse_soso(text):
    """Base maps of model shaders, with the multipurpose map beside each"""
    pairs = re.findall(r"^\s*base\s+=\s*(.*)\n\s*multipurpose\s+=\s*(.*)$", text, re.M)
    out = {}
    for base, multi in ((b.strip(), m.strip()) for b, m in pairs):
        if base != "<none>" and (base not in out or out[base] is None):
            out[base] = None if multi == "<none>" else multi
    return out


def parse_soso_details(text):
    return {t.strip() for t in re.findall(r"^\s*detail function=.*? map=(.*)$", text, re.M)} - {"<none>"}


def dump_bitmap(cmd, map_path, version, tag):
    with tempfile.TemporaryDirectory() as tmp:
        text = volta(cmd, map_path, "--halo-version", version, "-c", "bitm", "-n", tag,
                     "--dump-bitmaps", tmp + "/")
        # -n matches any name containing the tag's
        own = next((t for t in text.split("=== [bitm] ") if t.startswith(tag + " id=")), "")
        found = re.search(r"wrote (\S.*\.png) \(", own)
        if not found:
            return None
        return np.asarray(Image.open(found.group(1)).convert("RGBA"), dtype=np.float32) / 255.0


def height_from_normals(rgba, flip_green):
    """Frankot-Chellappa: the height whose gradient best matches the normals."""
    n = rgba[..., :3] * 2.0 - 1.0
    nz = np.maximum(n[..., 2], 0.2)
    p = -n[..., 0] / nz
    q = (n[..., 1] if flip_green else -n[..., 1]) / nz
    h, w = p.shape
    u = np.fft.fftfreq(w)[None, :] * 2 * np.pi
    v = np.fft.fftfreq(h)[:, None] * 2 * np.pi
    denom = u * u + v * v
    denom[0, 0] = 1.0
    z = (-1j * u * np.fft.fft2(p) - 1j * v * np.fft.fft2(q)) / denom
    z[0, 0] = 0
    return np.real(np.fft.ifft2(z))


def blur(img, radius):
    if radius <= 0:
        return img
    k = np.exp(-0.5 * (np.arange(-3 * radius, 3 * radius + 1) / radius) ** 2)
    k /= k.sum()
    out = img
    for axis in (0, 1):
        out = sum(np.roll(out, i - len(k) // 2, axis=axis) * w for i, w in enumerate(k))
    return out


def height_from_brightness(rgba, detail_blur):
    """Bright = raised, minus the slow variation a texture's own shading adds."""
    luma = rgba[..., :3] @ np.array([0.3, 0.59, 0.11], np.float32)
    return blur(luma - blur(luma, max(rgba.shape[0] // 16, 2)), detail_blur)


def normalise(h):
    lo, hi = np.percentile(h, [1, 99])
    return np.clip((h - lo) / max(hi - lo, 1e-6), 0, 1)


def resample(h, size):
    img = Image.fromarray((h * 65535).astype(np.uint16))
    return np.asarray(img.resize((size, size), Image.BILINEAR), dtype=np.float32) / 65535


# TexturePack::detail_repeats in the engine
DETAIL_REPEATS = 2

# How deep the shader takes a height map, in tiles: PARALLAX_BUMP_DEPTH and
# PARALLAX_DETAIL_DEPTH
DEPTHS = {"normals": 0.035, "brightness": 0.05}


def eased(h, degrees, depth):
    """No steeper than this on average, about the same middle height"""
    scale = h.shape[0] / 2 * depth
    gx, gy = np.roll(h, -1, 1) - np.roll(h, 1, 1), np.roll(h, -1, 0) - np.roll(h, 1, 0)
    slope = np.hypot(gx, gy).mean() * scale
    return h.mean() + (h - h.mean()) * min(np.tan(np.radians(degrees)) / max(slope, 1e-6), 1.0)


def cone_ratios(h, cone_max):
    """Widest upward cone per texel (tile uv per unit height) holding no higher texel."""
    size = h.shape[0]
    ratio = np.full(h.shape, cone_max, np.float32)
    for dy in range(-CONE_RADIUS, CONE_RADIUS + 1):
        rolled = np.roll(h, dy, axis=0)
        for dx in range(-CONE_RADIUS, CONE_RADIUS + 1):
            if dx == 0 and dy == 0:
                continue
            dist = np.hypot(dx, dy) / size
            rise = np.roll(rolled, dx, axis=1) - h
            np.minimum(ratio, np.where(rise > 1e-4, dist / np.maximum(rise, 1e-4), cone_max), out=ratio)
    return ratio


class DeepBump:
    """Single-image normal estimation; 256x256 tiles, overlapped, the texture wrapped"""

    def __init__(self, model):
        import onnxruntime as ort
        self.session = ort.InferenceSession(model, providers=["CPUExecutionProvider"])

    def __call__(self, gray):
        h, w = gray.shape
        tile, step = 256, 192
        pad = np.pad(gray, ((tile, tile), (tile, tile)), mode="wrap")
        out = np.zeros((3,) + pad.shape, np.float32)
        wsum = np.zeros(pad.shape, np.float32)
        ramp = np.minimum(np.arange(tile) + 1, tile - np.arange(tile)).astype(np.float32)
        weight = np.outer(ramp, ramp)
        for y in range(0, h + tile + 1, step):
            for x in range(0, w + tile + 1, step):
                patch = pad[y:y + tile, x:x + tile]
                if patch.shape != (tile, tile):
                    continue
                n = self.session.run(None, {"input": patch[None, None].astype(np.float32)})[0][0]
                out[:, y:y + tile, x:x + tile] += n * weight
                wsum[y:y + tile, x:x + tile] += weight
        n = (out / np.maximum(wsum, 1e-6))[:, tile:tile + h, tile:tile + w] * 2 - 1
        # DeepBump's green points up the image; ours along +v, down it
        return np.stack([n[0], -n[1], n[2]], -1)


def normals_from_brightness(rgba):
    g = blur(rgba[..., :3].mean(-1), 1.0)
    dx = (np.roll(g, -1, 1) - np.roll(g, 1, 1)) * g.shape[1] / 32
    dy = (np.roll(g, -1, 0) - np.roll(g, 1, 0)) * g.shape[0] / 32
    return np.stack([-dx, -dy, np.ones_like(g)], -1)


def resized(img, shape):
    return np.asarray(Image.fromarray(img.astype(np.float32)).resize(shape[1::-1], Image.BILINEAR))


def background(rgba, cfg={}):
    """Where a texture is the blank colour between its pieces: one shade, flat,
    over a fair share of it, and no brighter than "blank" where pieces are as
    smooth"""
    rgb = rgba[..., :3]
    flat = np.ones(rgb.shape[:2], bool)
    for axis in (0, 1):
        for shift in (-2, -1, 1, 2):
            flat &= np.abs(np.roll(rgb, shift, axis) - rgb).max(-1) < 0.02
    shades = (rgb * 31 + 0.5).astype(int) @ np.array([1024, 32, 1])
    out = np.zeros_like(flat)
    for shade, count in zip(*np.unique(shades[flat], return_counts=True)):
        if count > 0.02 * flat.size:
            out |= flat & (shades == shade)
    return out & (rgb.max(-1) <= cfg.get("blank", 1.0))


def filled(rgba):
    """The paint of a cutout spread into what is cut away, so its outline is no edge"""
    solid = (rgba[..., 3] > 0.5).astype(np.float32)
    rgb, weight = rgba[..., :3] * solid[..., None], solid
    out = rgb.copy()
    for radius in (2, 8, 32):
        near = blur(solid, radius)
        soft = np.stack([blur(rgba[..., c] * solid, radius) for c in range(3)], -1) / np.maximum(near, 1e-4)[..., None]
        take = (weight < 0.5) & (near > 0.02)
        out[take] = soft[take]
        weight = np.where(take, 1.0, weight)
    out[weight < 0.5] = (rgb.sum((0, 1)) / max(solid.sum(), 1))
    return np.concatenate([out, rgba[..., 3:]], -1)


def model_normals(rgba, cfg, deepbump, size, reflect=None):
    """A base map's normals. "denoise" smooths compression blocks first;
    "detail" adds the painted detail DeepBump smooths over, dark as recessed"""
    if cfg.get("cutout"):
        rgba = filled(rgba)
    if "strands" in cfg or "bark" in cfg:
        # Finer than these old textures hold, and drawn at twice what is kept
        rgba = np.stack([resized(rgba[..., c], (size * 2, size * 2)) for c in range(rgba.shape[-1])], -1)
    base = rgba
    if cfg.get("denoise"):
        base = np.stack([blur(rgba[..., c], cfg["denoise"]) for c in range(rgba.shape[-1])], -1)
    if not deepbump:
        return finish_normals(normals_from_brightness(base), rgba, cfg, size, reflect)
    n = deepbump(base[..., :3].mean(-1))
    if cfg.get("detail"):
        b = normals_from_brightness(base)[..., :2]
        n = np.concatenate([n[..., :2] / np.maximum(n[..., 2:3], 0.1) + cfg["detail"] * b, np.ones_like(n[..., :1])], -1)
    return finish_normals(n, rgba, cfg, size, reflect)


def cloth_normals(xy, rgba, cfg):
    """Cloth: lower "folds", which read as satin when deep, and the weave or
    scales painted on it at a mean slope of "pattern"; "lines" is -1 where
    they are outlined in a light colour"""
    size = rgba.shape[0]
    rgb = rgba[..., :3]
    if cfg.get("mask") == "suit":
        # Blue and teal, as Covenant undersuits are
        soft = np.stack([blur(rgb[..., c], size // 128) for c in range(3)], -1)
        cool = (np.minimum(soft[..., 1], soft[..., 2]) - soft[..., 0]) / np.maximum(soft.mean(-1), 0.03)
        cloth = step(0.15, 0.4, cool) * step(0.06, 0.14, soft.mean(-1)) * (1 - step(0.65, 0.8, soft.mean(-1)))
    elif cfg.get("mask") == "dark":
        # Near black beside pale armour
        cloth = 1 - step(0.2, 0.34, blur(rgb.mean(-1), size // 128))
    else:
        cloth = 1 - resized(flesh_mask(rgba, None, 128)[..., 0] / 255.0, xy.shape)
    cloth = cloth * (1 - background(rgba, cfg))
    lum = rgb.mean(-1)
    band = blur(lum, size // 400) - blur(lum, size // 64)
    # Even out the contrast, so that the pattern carries into the shade
    band /= np.sqrt(blur(band * band, size // 32)) + 0.008
    band = np.clip(band, -2, 2) * cfg.get("lines", 1)
    dx = np.roll(band, 1, 1) - np.roll(band, -1, 1)
    dy = np.roll(band, 1, 0) - np.roll(band, -1, 0)
    slope = np.stack([dx, dy], -1)
    slope *= cfg["pattern"] / max((np.abs(slope).mean(-1) * cloth).sum() / max(cloth.sum(), 1), 1e-3)
    cloth = cloth[..., None]
    return xy * (1 - cloth) + (xy * cfg["folds"] + slope) * cloth


def sampled(img, y, x):
    """Bilinear, wrapped"""
    h, w = img.shape
    y0, x0 = np.floor(y).astype(int), np.floor(x).astype(int)
    fy, fx = y - y0, x - x0
    y0, y1, x0, x1 = y0 % h, (y0 + 1) % h, x0 % w, (x0 + 1) % w
    return ((img[y0, x0] * (1 - fx) + img[y0, x1] * fx) * (1 - fy)
            + (img[y1, x0] * (1 - fx) + img[y1, x1] * fx) * fy)


def pieces(mask):
    """Each connected part of a mask, as a mask"""
    label = np.where(mask, np.arange(1, mask.size + 1).reshape(mask.shape), 0)
    while True:
        grown = label.copy()
        for axis in (0, 1):
            for shift in (-1, 1):
                grown = np.maximum(grown, np.roll(label, shift, axis))
        # A whole run along a row or column at a time
        for axis in (0, 1):
            for flip in (False, True):
                g = np.flip(grown, axis) if flip else grown
                m = np.flip(mask, axis) if flip else mask
                g = np.moveaxis(np.where(m, g, 0), axis, 0)
                for i in range(1, g.shape[0]):
                    g[i] = np.where(g[i] > 0, np.maximum(g[i], g[i - 1]), 0)
                g = np.moveaxis(g, 0, axis)
                grown = np.flip(g, axis) if flip else g
        if (grown == label).all():
            break
        label = grown
    return [label == k for k in np.unique(label) if k]


def strand_normals(xy, rgba, cfg, mask):
    """Skin that is a bundle of worms: cords side by side along the flow of the
    paint, "width" texels of 512 across and "length" long, at a mean slope of
    "relief"; "folds" of what was there and "paint" of the painted bundles stay"""
    h, w = xy.shape[:2]
    lum = resized(rgba[..., :3].mean(-1), (h, w))
    soft = blur(lum, h // 170)
    gx, gy = (np.roll(soft, -1, 1) - np.roll(soft, 1, 1)), (np.roll(soft, -1, 0) - np.roll(soft, 1, 0))
    # The paint changes least along its flow; the outline of a piece is no paint
    inner = step(0.8, 0.98, blur(mask, max(h // 200, 1)))
    paint = [gx * gx, gy * gy, gx * gy]
    flow = np.stack([blur(v * inner, h // 28) for v in paint], -1)
    flow /= flow[..., :2].sum(-1, keepdims=True) + 1e-9
    if "piece" in cfg:
        # Small pieces have more rim than paint: each leans to one way overall,
        # one too thin to hold any paint clear of it to its length
        for piece in pieces(mask > 0.3):
            whole = np.array([(v * inner)[piece].sum() for v in paint])
            flow[piece] += cfg["piece"] * whole / (whole[:2].sum() + 1e-9)
            if piece.sum() > 16:
                spread, axes = np.linalg.eigh(np.cov(np.nonzero(piece)))
                ny, nx = axes[:, 0]
                slim = step(0.6, 0.9, 1 - spread[0] / spread[1]) * (1 - step(0.012, 0.018, np.sqrt(spread[0]) / h))
                flow[piece] += 4 * cfg["piece"] * slim * np.array([nx * nx, ny * ny, nx * ny])
    jxx, jyy, jxy = (flow[..., i] for i in range(3))
    angle = 0.5 * np.arctan2(2 * jxy, jxx - jyy) + np.pi / 2
    dx, dy = np.cos(angle), np.sin(angle)
    unit = h / 512
    noise = np.random.default_rng(7).standard_normal((h, w))
    noise = blur(noise, max(int(round(cfg["width"] * unit / 2)), 1))
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    steps = int(cfg["length"] * unit / 2)
    total = noise.copy()
    for side in (1, -1):
        y, x, px, py = yy.copy(), xx.copy(), side * dx, side * dy
        for _ in range(steps):
            y, x = y + py, x + px
            iy, ix = np.round(y).astype(int) % h, np.round(x).astype(int) % w
            vx, vy = dx[iy, ix], dy[iy, ix]
            turn = np.where(vx * px + vy * py < 0, -1, 1)
            px, py = vx * turn, vy * turn
            total += sampled(noise, y, x)
    # Where the streaks change sign are the gaps, and a cord swells between them
    total -= blur(total, h // 40)
    total /= total.std() + 1e-6
    cords = np.sqrt(np.abs(total) + 0.02)
    bundles = blur(lum, max(h // 256, 1)) - blur(lum, h // 20)
    bundles /= np.sqrt((bundles ** 2 * mask).sum() / max(mask.sum(), 1)) + 1e-6
    height = cords + cfg.get("paint", 0.5) * bundles
    slope = np.stack([np.roll(height, 1, 1) - np.roll(height, -1, 1),
                      np.roll(height, 1, 0) - np.roll(height, -1, 0)], -1)
    slope *= cfg["relief"] / max((np.abs(slope).mean(-1) * mask).sum() / max(mask.sum(), 1), 1e-3)
    slope /= np.maximum(np.linalg.norm(slope, axis=-1, keepdims=True) / 2.0, 1)
    mask = mask[..., None]
    return xy * (1 - mask) + (xy * cfg["folds"] + slope) * mask


def blur_axis(img, radius, axis):
    k = np.exp(-0.5 * (np.arange(-3 * radius, 3 * radius + 1) / radius) ** 2)
    return sum(np.roll(img, i - len(k) // 2, axis) * w for i, w in enumerate(k / k.sum()))


def bark_normals(rgba, cfg, size):
    """Plates with furrows cut between them where the paint is dark, joined up
    along the grain, which runs up the image. Equally deep in the light and
    dark parts of a trunk"""
    lum = rgba[..., :3].mean(-1)
    # Shading all the way around a trunk is no furrow
    lum = lum - lum.mean(1, keepdims=True)
    lum = np.asarray(Image.fromarray(lum.astype(np.float32)).resize((size, size), Image.BICUBIC))
    height = np.zeros_like(lum)
    for width, grain, depth in cfg["furrows"]:
        r = max(int(round(width * size / 512)), 1)
        band = blur(lum, r) - blur(lum, r * 3)
        if grain > 1:
            band = blur_axis(band, int(r * grain), 0)
        band /= np.sqrt(blur(band ** 2, size // 12)) + 0.3 * band.std() + 1e-6
        # Flat on top, sharp at the bottom
        height -= depth * r * np.log1p(np.exp(-2.5 * band - 1.0))
    dx = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) / 2
    dy = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) / 2
    xy = -np.stack([dx, dy], -1)
    return xy * cfg["relief"] / max(np.abs(xy).mean(), 1e-6)


def scuffs(rgba, cfg, size):
    """Scratches in bunches and shallow dents, where the paint is light enough
    to be a bare panel. The same ones every bake"""
    rng = np.random.default_rng(cfg.get("seed", 1))
    scale = 2
    full = size * scale
    scratches = Image.new("L", (full, full))
    draw = ImageDraw.Draw(scratches)
    for _ in range(cfg.get("bunches", 90)):
        centre, angle = rng.random(2) * full, rng.random() * np.pi
        for _ in range(rng.integers(2, 9)):
            at = centre + rng.normal(0, 0.012, 2) * full
            turn = angle + rng.normal(0, 0.15)
            half = rng.uniform(0.004, 0.035) * full * np.array([np.cos(turn), np.sin(turn)])
            bend = rng.normal(0, 0.06) * half[::-1]
            draw.line([tuple(at - half), tuple(at + bend), tuple(at + half)],
                      fill=int(rng.integers(90, 256)), width=int(rng.integers(2, 5)))
    depth = np.asarray(scratches.resize((size, size), Image.BOX), np.float32) / 255
    dents = np.zeros((size, size), np.float32)
    v, u = np.mgrid[0:size, 0:size] / size
    for _ in range(cfg.get("dents", 60)):
        cu, cv, radius = *rng.random(2), rng.uniform(0.004, 0.014)
        dents = np.maximum(dents, np.exp(-((u - cu) ** 2 + (v - cv) ** 2) / radius ** 2) * rng.uniform(0.3, 1) * radius)
    h = -(depth * cfg.get("scratch", 0.0012) + dents * cfg.get("dent", 0.35))
    lum = resized(blur(rgba[..., :3].mean(-1), rgba.shape[0] // 128), (size, size))
    paint = step(0.12, 0.22, lum)[..., None]
    return -np.stack([np.gradient(h, axis=1), np.gradient(h, axis=0)], -1) * size * paint


def finish_normals(n, rgba, cfg, size, reflect=None):
    """Keep detail, drop the broad bulges a model's own shape already has"""
    xy = n[..., :2] / np.maximum(n[..., 2:3], 0.1)
    radius = max(n.shape[0] // cfg.get("highpass", 16), 1)
    xy = xy - np.stack([blur(xy[..., 0], radius), blur(xy[..., 1], radius)], -1)
    if cfg.get("invert"):
        xy = -xy
    if "relief" in cfg:
        # Same mean slope whatever DeepBump made of the texture; it reads some as near flat
        xy *= min(cfg["relief"] / max(np.abs(xy).mean(), 1e-3), 8.0)
    if "max_relief" in cfg:
        xy *= min(cfg["max_relief"] / max(np.abs(xy).mean(), 1e-3), 1.0)
    h, w = xy.shape[:2]
    v, u = np.mgrid[0:h, 0:w]
    v, u = (v + 0.5) / h, (u + 0.5) / w
    if "core" in cfg:
        # Slopes this small are stains and noise, not shape
        xy *= step(0.5 * cfg["core"], 1.5 * cfg["core"], np.linalg.norm(xy, axis=-1))[..., None]
    if "mirror" in cfg and reflect is not None:
        # Polished parts are smooth; only what the artists left dull has relief
        lo, hi = cfg["mirror"]
        xy *= (1 - step(lo, hi, resized(blur(reflect, reflect.shape[0] // 256), (h, w))))[..., None]
    if "hull" in cfg:
        # Painted shell is smooth, told by its colour; the machinery in it is not
        shell = hue_mask(rgba, 512, cfg["hull"])[..., 0] / 255.0
        xy *= (1 - (1 - cfg["hull"].get("keep", 0.2)) * resized(shell, (h, w)))[..., None]
    if "contrast" in cfg:
        # Folds only where the paint has them: local contrast of the shading
        lum = blur(rgba[..., :3].mean(-1), rgba.shape[0] // 256)
        soft = blur(lum, rgba.shape[0] // 24)
        local = np.sqrt(blur((lum - soft) ** 2, rgba.shape[0] // 40)) / np.maximum(soft, 0.1)
        lo, hi = cfg["contrast"]
        xy *= (0.15 + 0.85 * step(lo, hi, resized(local, (h, w))))[..., None]
    if cfg.get("islands", True):
        # The rim of each piece is where the paint stops, not an edge of the model
        near = blur(background(rgba, cfg).astype(np.float32), rgba.shape[0] / 128)
        xy *= (1 - step(0.02, 0.2, resized(near, (h, w))))[..., None]
    if "bark" in cfg:
        xy = bark_normals(rgba, cfg["bark"], h)
    if "cloth" in cfg:
        xy = cloth_normals(xy, rgba, cfg["cloth"])
    if "strands" in cfg:
        # Their own colours, where the surface's mask covers more than the cords
        skin = hue_mask(rgba, 256, cfg["strands"].get("mask", cfg["surface"]))[..., 0] / 255.0
        xy = strand_normals(xy, rgba, cfg["strands"], resized(skin, (h, w)))
    if "scuffs" in cfg:
        if h < size:
            xy = np.stack([resized(xy[..., i], (size, size)) for i in (0, 1)], -1)
            h, w = size, size
            v, u = (np.mgrid[0:h, 0:w] + 0.5) / size
        xy = xy + scuffs(rgba, cfg["scuffs"], size)
    for u0, v0, u1, v1 in cfg.get("flat", []):
        # A painted edge that is no shape at all
        away = np.hypot(np.maximum(np.maximum(u0 - u, u - u1), 0), np.maximum(np.maximum(v0 - v, v - v1), 0))
        xy *= step(0.0, 0.03, away)[..., None]
    for cu, cv, ru, rv in cfg.get("eyes", []):
        # A ball in its socket: rounded out to the rim, then sloping back up to the face
        du, dv = (u - cu) / ru, (v - cv) / rv
        d = np.maximum(np.hypot(du, dv), 1e-3)
        slope = np.where(d < 1, 0.9 * d, -0.6 * np.clip((1.6 - d) / 0.6, 0, 1)) / d
        inside = step(1.9, 1.5, d)[..., None]
        xy = xy * (1 - inside) + np.stack([du, dv], -1) * slope[..., None] * inside
    xy *= cfg.get("strength", 1.0)
    if "border" in cfg:
        # A map whose edges meet elsewhere on the model: flat there, so no seam shows
        edge = np.minimum(np.minimum(u, 1 - u), np.minimum(v, 1 - v))
        xy *= step(0.0, cfg["border"], edge)[..., None]
    n = np.concatenate([xy, np.ones_like(xy[..., :1])], -1)
    n /= np.linalg.norm(n, axis=-1, keepdims=True)
    img = Image.fromarray((np.clip(n * 0.5 + 0.5, 0, 1) * 255 + 0.5).astype(np.uint8))
    rgb = np.asarray(img.resize((size, size), Image.BILINEAR))
    return rgb[..., :2]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("maps", nargs="+")
    ap.add_argument("--volta", required=True, help="command that runs VoltaInfo, map path appended")
    ap.add_argument("--halo-version", default="xbox")
    ap.add_argument("--materials", help="per-bitmap overrides (JSON)")
    ap.add_argument("--height-size", type=int, default=256)
    ap.add_argument("--normal-size", type=int, default=512)
    ap.add_argument("--no-heights", action="store_true")
    ap.add_argument("--mask-size", type=int, default=128)
    ap.add_argument("--only", help="bake just the bitmaps matching this wildcard")
    ap.add_argument("--no-normals", action="store_true")
    ap.add_argument("--deepbump", help="DeepBump's ONNX model (deepbump256.onnx) for model normals")
    ap.add_argument("--out", required=True)
    ap.add_argument("--preview", help="directory for PNGs of each baked image")
    args = ap.parse_args()

    overrides = json.load(open(args.materials)) if args.materials else {}
    defaults = overrides.pop("defaults", {})
    cone_max = CONE_RADIUS / args.height_size
    deepbump = DeepBump(args.deepbump) if args.deepbump and not args.no_normals else None

    heights = {}  # tag -> (map, source)
    normals = {}  # tag -> map
    details = {}  # the same, for detail maps
    for map_path in args.maps:
        if not args.no_heights:
            for s in parse_senv(volta(args.volta, map_path, "--halo-version", args.halo_version, "-c", "senv")):
                if s["bump"]:
                    heights.setdefault(s["bump"], (map_path, "normals"))
                if s["primary"] and s["secondary"]:
                    for slot in ("primary", "secondary"):
                        heights.setdefault(s[slot], (map_path, "brightness"))
        if not args.no_normals:
            soso = volta(args.volta, map_path, "--halo-version", args.halo_version, "-c", "soso")
            for tag, multi in parse_soso(soso).items():
                normals.setdefault(tag, (map_path, multi))
            for tag in parse_soso_details(soso):
                details.setdefault(tag, (map_path, None))
    if args.only:
        heights = {t: v for t, v in heights.items() if fnmatch.fnmatchcase(t, args.only)}
        normals = {t: v for t, v in normals.items() if fnmatch.fnmatchcase(t, args.only)}
        details = {t: v for t, v in details.items() if fnmatch.fnmatchcase(t, args.only)}
    for tag, cfg in overrides.items():
        if "source" in cfg and tag in heights:
            heights[tag] = (heights[tag][0], cfg["source"])

    def override(tag):
        """Exact tag first, then the first wildcard key matching it"""
        if tag in overrides:
            return overrides[tag]
        return next((v for k, v in overrides.items() if "*" in k and fnmatch.fnmatchcase(tag, k)), {})

    # The engine shows these where a base map has no normals; only those asked for
    normals.update({t: v for t, v in details.items() if override(t).get("detail_map")})

    entries = {}  # tag -> [(kind, rg)]
    def preview(tag, suffix, img):
        if args.preview:
            os.makedirs(args.preview, exist_ok=True)
            Image.fromarray(img).save(os.path.join(args.preview, re.sub(r"[^A-Za-z0-9]+", "_", tag) + suffix + ".png"))

    for tag, (map_path, source) in sorted(heights.items()):
        cfg = {**defaults.get(source, {}), **override(tag)}
        if cfg.get("skip"):
            continue
        rgba = dump_bitmap(args.volta, map_path, args.halo_version, tag)
        if rgba is None:
            print(f"  skipped {tag}: no pixels", file=sys.stderr)
            continue
        if source == "normals":
            h = blur(height_from_normals(rgba, cfg.get("flip_green", False)), cfg.get("blur", 0))
        else:
            h = height_from_brightness(rgba, cfg.get("blur", 1.0))
        h = normalise(h)
        if cfg.get("invert"):
            h = 1 - h
        h = cfg.get("base", 0.0) + cfg.get("range", 1.0) * h
        h = np.clip(resample(h, args.height_size), 0, 1)
        if "max_slope" in cfg:
            h = eased(h, cfg["max_slope"], DEPTHS[source])
        cones = cone_ratios(h, cone_max)
        rg = (np.clip(np.stack([h, np.sqrt(cones / cone_max)], -1), 0, 1) * 255 + 0.5).astype(np.uint8)
        entries.setdefault(tag, []).append((KIND_HEIGHT, rg))
        print(f"  height  {source:10} {tag}")
        preview(tag, "_height", np.concatenate([rg[..., 0], rg[..., 1]], axis=1))

    for tag, (map_path, multi) in sorted(normals.items()):
        cfg = {**defaults.get("model", {}), **override(tag)}
        if cfg.get("skip"):
            continue
        rgba = dump_bitmap(args.volta, map_path, args.halo_version, tag)
        if rgba is None:
            print(f"  skipped {tag}: no pixels", file=sys.stderr)
            continue
        pixels = dump_bitmap(args.volta, map_path, args.halo_version, multi) if multi and "mirror" in cfg else None
        reflect = None if pixels is None else pixels[..., REFLECT_CHANNEL.get(args.halo_version, 2)]
        repeats = DETAIL_REPEATS if cfg.get("detail_map") else 1
        rg = model_normals(rgba, cfg, deepbump, args.normal_size // repeats, reflect)
        rg = np.tile(rg, (repeats, repeats, 1))
        entries.setdefault(tag, []).append((KIND_NORMAL, rg))
        print(f"  normal  {'deepbump' if deepbump else 'brightness':10} {tag}")
        preview(tag, "_normal", np.concatenate([rg, np.full(rg.shape[:2] + (1,), 255, np.uint8)], -1))
        if "surface" in cfg:
            entries[tag].append((KIND_SURFACE, surface_params(cfg["surface"])))
            mask = cfg["surface"].get("mask")
            if mask:
                if mask == "skin":
                    rg = skin_mask(rgba, args.mask_size, cfg["surface"])
                elif mask == "hue":
                    rg = hue_mask(rgba, args.mask_size, cfg["surface"])
                else:
                    glow = dump_bitmap(args.volta, map_path, args.halo_version, multi) if multi else None
                    rg = flesh_mask(rgba, glow, args.mask_size)
                entries[tag].append((KIND_MASK, rg))
                preview(tag, "_mask", np.concatenate([rg[..., 0], rg[..., 1]], axis=1))

    with open(args.out, "wb") as f:
        f.write(b"BXTP" + struct.pack("<IfI", 2, cone_max, len(entries)))
        for tag, kinds in sorted(entries.items()):
            name = tag.encode()
            f.write(struct.pack("<H", len(name)) + name + struct.pack("<B", len(kinds)))
            for kind, rg in kinds:
                f.write(struct.pack("<BHH", kind, rg.shape[1], rg.shape[0]) + rg.tobytes())
    print(f"{len(entries)} bitmaps to {args.out}")


if __name__ == "__main__":
    main()
