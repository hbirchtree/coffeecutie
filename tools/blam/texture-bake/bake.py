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
  relief  model shaders: heights for tessellated models, made as "shapes" in
          materials.json says for the first pattern that fits.
          R = height over relief_max, 128 at the surface, G = how much the
          model is rounded, the same all over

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
from PIL import Image, ImageDraw, ImageFilter

CONE_RADIUS = 24  # texels searched around each texel; cones are clamped to it
KIND_HEIGHT = 1
KIND_NORMAL = 2
KIND_SURFACE = 3
KIND_MASK = 4
KIND_RELIEF = 5
RELIEF_MAX = 0.04  # height at either end, in widths of the texture: TexturePack::relief_max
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
            "base": slot("base"),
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


def painted_grooves(rgba, cfg):
    """1 where a thin dark line is painted, against what lies either side of
    it; stains fade out too slowly to count. "copy" takes one strip's from
    another of the same design, as u0, u1 and the way back to it"""
    def wrapped(img, reach, kind):
        pad = Image.fromarray((np.pad(img, reach, mode="wrap") * 255).astype(np.uint8))
        return np.asarray(pad.filter(kind(2 * reach + 1)), np.float32)[reach:-reach, reach:-reach] / 255

    lum = wrapped(rgba[..., :3].mean(-1), 1, ImageFilter.MedianFilter)
    reach = cfg.get("reach", 6)
    around = wrapped(wrapped(lum, reach, ImageFilter.MaxFilter), reach, ImageFilter.MinFilter)
    groove = step(*cfg.get("contrast", [0.3, 0.55]), (around - lum) / np.maximum(around, 0.12))
    w = groove.shape[1]
    out = groove.copy()
    for u0, u1, back in cfg.get("copy", []):
        cols = np.arange(int(u0 * w), int(u1 * w))
        out[:, cols] = groove[:, (cols - int(round(back * w))) % w]
    return blur(out, cfg.get("blur", 0.7))


def groove_normals(groove, cfg, size):
    """Slopes down into painted grooves; the texture's texels are square"""
    slope = [(np.roll(groove, -1, axis) - np.roll(groove, 1, axis)) / 2 * cfg.get("slope", 1.6) for axis in (1, 0)]
    xy = np.stack([resized(s, (size, size)) for s in slope], -1)
    n = np.concatenate([xy, np.ones_like(xy[..., :1])], -1)
    n /= np.linalg.norm(n, axis=-1, keepdims=True)
    return (np.clip(n[..., :2] * 0.5 + 0.5, 0, 1) * 255 + 0.5).astype(np.uint8)


def band_noise(size, cycles, rng, stretch=1.0):
    """Tiling noise of about `cycles` waves across, unit spread; stretched
    along u by `stretch`"""
    f = np.hypot(np.fft.fftfreq(size)[:, None], np.fft.fftfreq(size)[None, :] * stretch) * size
    band = np.exp(-0.5 * ((f - cycles) / max(cycles * 0.35, 0.75)) ** 2)
    n = np.real(np.fft.ifft2(np.fft.fft2(rng.standard_normal((size, size))) * band))
    return n / max(n.std(), 1e-6)


def valleys(size, cfg):
    """Flat-bottomed troughs along u where stretched noise runs low, each
    "troughs" entry [cycles, depth, stretch]; and "scores", thin grooves along u that
    wander a little and come and go: count, width and wander in texels, depth"""
    rng = np.random.default_rng(cfg.get("seed", 1))
    h = np.zeros((size, size))
    for cycles, depth, stretch in cfg.get("troughs", []):
        h -= depth * step(-0.4, -1.0, band_noise(size, cycles, rng, stretch))
    sc = cfg.get("scores")
    if sc:
        y = np.arange(size)[:, None]
        x = np.arange(size)
        line = lambda: np.real(np.fft.ifft(np.fft.fft(rng.standard_normal(size)) * (np.abs(np.fft.fftfreq(size) * size) <= 3)))
        for _ in range(sc["count"]):
            path = rng.uniform(0, size) + sc.get("wander", 2) * line() / max(line().std(), 1e-6)
            fade = np.clip(line() * 4 + 0.3, 0, 1) * rng.uniform(0.5, 1)
            d = (y - path[None, :] + size / 2) % size - size / 2
            h -= sc["depth"] * fade[None, :] * np.clip(1 - np.abs(d) / sc["width"], 0, 1)
    wrap = lambda d: (d + size / 2) % size - size / 2
    y, x = np.mgrid[0:size, 0:size].astype(np.float32)
    dp = cfg.get("dips")
    for _ in range(dp["count"] if dp else 0):
        # Small soft pits, in texels
        r = dp["radius"] * rng.uniform(0.5, 1.5)
        dist = np.hypot(wrap(x - rng.uniform(0, size)), wrap(y - rng.uniform(0, size)))
        h -= dp["depth"] * rng.uniform(0.5, 1) * np.exp(-0.5 * (dist / r) ** 2)
    sf = cfg.get("scuffs")
    for _ in range(sf["count"] if sf else 0):
        # Short shallow scrapes any way, fading at their ends
        cx, cy, a = rng.uniform(0, size), rng.uniform(0, size), rng.uniform(0, np.pi)
        half = sf["length"] * rng.uniform(0.4, 1) / 2
        dx, dy = wrap(x - cx), wrap(y - cy)
        along = dx * np.cos(a) + dy * np.sin(a)
        across = -dx * np.sin(a) + dy * np.cos(a)
        ends = np.clip(1 - np.abs(along) / half, 0, 1) ** 0.5
        h -= sf["depth"] * rng.uniform(0.4, 1) * ends * np.clip(1 - np.abs(across) / sf["width"], 0, 1)
    return h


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
DEPTHS = {"normals": 0.035, "grooves": 0.035, "brightness": 0.05}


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


def seam_mask(rgba, cfg):
    """1 in thin dark lines that run on for a while, not in grime or painted
    shading"""
    lum = blur(rgba[..., :3].mean(-1), 0.5)
    reach = cfg.get("reach", 2)
    img = Image.fromarray((np.clip(lum, 0, 1) * 255 + 0.5).astype(np.uint8))
    around = img.filter(ImageFilter.MaxFilter(2 * reach + 1)).filter(ImageFilter.MinFilter(2 * reach + 1))
    around = np.asarray(around, np.float32) / 255
    dip = np.maximum(around - lum, 0) / (around + 0.05)
    v, u = np.mgrid[0:dip.shape[0], 0:dip.shape[1]]
    run = cfg.get("run", 10)
    line = np.zeros_like(dip)
    for angle in np.arange(24) * np.pi / 12:
        # One way only, so that a line counts up to its end
        ahead = sum(sampled(dip, v + np.sin(angle) * t, u + np.cos(angle) * t) for t in range(run + 1))
        line = np.maximum(line, ahead / (run + 1))
    seam = blur(step(*cfg.get("contrast", [0.08, 0.25]), 1.3 * np.minimum(line, dip)), 0.7)
    if "outside" in cfg:
        seam = seam * (1 - resized(covers(cfg["outside"], 512), seam.shape))
    return seam


def seam_normals(rgba, cfg, size):
    """Panels are flat: slopes only into their seams"""
    seam = seam_mask(rgba, cfg)
    slope = cfg.get("slope", 0.8)
    return np.stack([resized(np.gradient(seam, axis=a) * slope, (size, size)) for a in (1, 0)], -1)


def ridges(rgba, cfg, size):
    """Straight along u, where rows are brighter than those around them"""
    rows = resized(rgba[..., :3].mean(-1), (size, size)).mean(1, keepdims=True).repeat(size, 1)
    smooth, around = (blur(rows, cfg[k] * size) for k in ("smooth", "reach"))
    v = (np.arange(size)[:, None] + 0.5) / size
    on = step(*cfg["contrast"], (smooth - around) / (around + 0.03))
    return on * step(cfg["rim"], cfg["rim"] + 0.04, np.minimum(v, 1 - v)) * cfg["height"]


def covers(areas, size):
    """1 inside of any of the areas, each u0, v0, u1, v1 or an outline of u, v pairs"""
    img = Image.new("L", (size, size))
    for area in areas:
        if np.ndim(area) == 1:
            u0, v0, u1, v1 = area
            area = [(u0, v0), (u1, v0), (u1, v1), (u0, v1)]
        ImageDraw.Draw(img).polygon([(u * size, v * size) for u, v in area], fill=255)
    return np.asarray(img, np.float32) / 255


def wide_blur(img, radius):
    """blur() at a lower resolution, where nobody can tell"""
    by = max(int(radius // 3), 1)
    small = np.asarray(Image.fromarray(img.astype(np.float32)).resize((img.shape[1] // by, img.shape[0] // by), Image.BOX))
    return resized(blur(small, radius / by), img.shape)


def creased(lines, width, size):
    """1 along lines through the given points, fading towards their ends and
    `width` to either side"""
    v, u = (np.mgrid[0:size, 0:size] + 0.5) / size
    out = np.zeros((size, size), np.float32)
    for line in lines:
        # Smooth between the points
        path = np.array(line, float)
        for _ in range(2):
            path = np.stack([np.interp(np.linspace(0, len(path) - 1, 2 * len(path)), np.arange(len(path)), path[:, i]) for i in (0, 1)], -1)
            path[1:-1] = (path[:-2] + 2 * path[1:-1] + path[2:]) / 4
        steps = np.linspace(0, len(path) - 1, 160)
        x, y = (np.interp(steps, np.arange(len(path)), path[:, i]) for i in (0, 1))
        for px, py, t in zip(x, y, np.linspace(0, 1, 160)):
            fade = min(1, 5 * min(t, 1 - t) + 0.1)
            out = np.maximum(out, fade * np.exp(-((u - px) ** 2 + (v - py) ** 2) / width ** 2))
    return out


def carved(rgba, cfg, size):
    """How deep each spot is cut into the surface, in widths of the texture.
    Each of "cuts" takes what is darker ("dark") or lighter ("light") than its
    surroundings, all but the light tops ("tops"), what is darker than a set
    level ("below"), what has a "hue", or all of the areas it is "within", but for
    those it is "outside" of. "edge" is how soft its edges are. "ramp" is from
    where to where it gets as deep as that, as
    u0, v0, u1, v1. "folds" add to that: they follow the shading, what is lit
    out of the surface and what is dark into it, as deep as "depth" where it
    differs by "contrast". A "dome" is an area raised by "depth" in its middle.
    A "band" is an area raised by "depth", or what has a "hue" within it. "creases" are lines drawn by hand, "width" to either side. Radii are in 256ths"""
    deep = np.zeros((size, size), np.float32)
    scale = size / 256
    lum = resized(rgba[..., :3].mean(-1), (size, size))
    # The blank between pieces is no surrounding of theirs
    blank = background(rgba, cfg) if cfg.get("islands", True) else np.zeros(rgba.shape[:2], bool)
    solid = 1 - resized(blank.astype(np.float32), (size, size))
    folds = np.zeros_like(deep)
    cuts = [(cut, False) for cut in cfg.get("cuts", [])]
    for cut, fold in cuts + [(cut, True) for cut in cfg.get("folds", [])]:
        smooth = blur(lum, cut.get("smooth", 0.5) * scale)
        reach = cut.get("reach", 10) * scale
        around = wide_blur(lum * solid, reach) / np.maximum(wide_blur(solid, reach), 1e-3)
        apart = (smooth - around) / (around + 0.03)
        on = np.ones_like(deep)
        if "dark" in cut:
            on = step(*cut["dark"], -apart)
        if "light" in cut:
            on = step(*cut["light"], apart)
        if "tops" in cut:
            on = 1 - step(*cut["tops"], apart)
        if "hue" in cut:
            on = on * hue_mask(rgba, size, cut)[..., 0] / 255.0
        if "band" in cut or (fold and "hue" in cut):
            # Rounded across: its edges blurred as far as "edge" says
            area = covers(cut["band"], size) if "band" in cut else np.ones_like(deep)
            if "hue" in cut:
                area = area * hue_mask(rgba, size, cut)[..., 0] / 255.0
            band = blur(area, cut.get("edge", 0.0) * scale)
            on = -band / max(band.max(), 1e-3)
        elif "creases" in cut:
            on = creased(cut["creases"], cut["width"] / 256, size)
        elif "dome" in cut:
            u0, v0, u1, v1 = cut["dome"]
            v, u = (np.mgrid[0:size, 0:size] + 0.5) / size
            on = -np.clip(1 - ((2 * u - u0 - u1) / (u1 - u0)) ** 2, 0, 1) * np.clip(1 - ((2 * v - v0 - v1) / (v1 - v0)) ** 2, 0, 1)
        elif fold:
            # What is near black is no deeper for its noise
            on = np.tanh((around - smooth) / (around + 0.1) / cut["contrast"])
        if "below" in cut:
            on = on * (1 - step(*cut["below"], smooth))
        if "within" in cut:
            inside = covers(cut["within"], size)
            on = on * (blur(inside, 2 * scale) if fold else inside)
        if "outside" in cut:
            on = on * (1 - covers(cut["outside"], size))
        if "ramp" in cut:
            u0, v0, u1, v1 = cut["ramp"]
            v, u = (np.mgrid[0:size, 0:size] + 0.5) / size
            on = on * np.clip(((u - u0) * (u1 - u0) + (v - v0) * (v1 - v0)) / np.hypot(u1 - u0, v1 - v0) ** 2, 0, 1)
        # Up to the rim of the piece, whose blank side must not pull it back up
        near = blur(solid, scale)
        on = np.where(solid > 0.5, on, blur(on * solid, scale) / np.maximum(near, 1e-3) * (near > 0.02))
        if fold:
            folds += blur(on, 0.4 * scale) * cut["depth"]
        else:
            deep = np.maximum(deep, blur(on, cut.get("edge", 0.4) * scale) * cut["depth"])
    if cfg.get("seams"):
        seam = resized(seam_mask(rgba, cfg), (size, size))
        if "seams_within" in cfg:
            seam = seam * covers(cfg["seams_within"], size)
        deep = np.maximum(deep, seam * cfg["seams"])
    deep = deep + folds
    if "flat" in cfg:
        deep = deep * (1 - covers(cfg["flat"], size))
    return deep


def carved_normals(deep, lit):
    """The slopes of what is cut in, no steeper than light can show"""
    xy = np.stack([np.gradient(deep, axis=a) for a in (1, 0)], -1) * deep.shape[0] * lit
    return xy / np.sqrt(1 + (xy ** 2).sum(-1, keepdims=True))


def with_eyes(h, eyes):
    """Balls in place of whatever the paint of an eye made: a pupil is no hole.
    One of strength 0 is left as its model has it"""
    v, u = (np.mgrid[0:h.shape[0], 0:h.shape[1]] + 0.5) / h.shape[0]
    for cu, cv, ru, rv, *strength in eyes:
        d = np.hypot((u - cu) / ru, (v - cv) / rv)
        ball = 0.35 * min(ru, rv, 0.03) * (strength or [1])[0] * np.maximum(1 - d ** 2, 0)
        h = h + (ball - h) * step(1.6, 1.1, d)
    return h


def shaped(rgba, rg, deep, cfg, size):
    """Height for tessellation, in widths of the texture. The surface is the
    highest there is of made things: parts are cut `deep` into it, see carved(),
    and "ridges" run along u. "soft" follows the normals, more in than out.
    "sharpen" gives back what shrinking to `size` blurs away, by "amount" in
    the areas it is within"""
    h = -resized(deep, (size, size))
    for area in cfg.get("sharpen", []):
        inside = blur(covers(area["within"], size), 1.0)
        h += area["amount"] * (h - blur(h, 1.0)) * inside
    if "ridges" in cfg:
        h += ridges(rgba, cfg["ridges"], size)
    if cfg.get("soft"):
        n = np.concatenate([rg.astype(np.float32) / 255, np.ones(rg.shape[:2] + (1,), np.float32)], -1)
        xy = n[..., :2] * 2 - 1
        n[..., 2] = np.sqrt(np.maximum(1 - (xy ** 2).sum(-1), 0.04)) / 2 + 0.5
        soft = height_from_normals(n, False)
        # Broad swells are the model's own shape, or drift between texture islands
        soft = (soft - blur(soft, soft.shape[0] / 48)) / soft.shape[0]
        soft = np.clip(blur(soft, soft.shape[0] / size / 2), -0.02, 0.02)
        h += resized(np.where(soft > 0, soft * 0.25, soft), (size, size)) * cfg["soft"]
    h = with_eyes(h, cfg.get("eyes", []))
    if "flat" in cfg:
        # Nothing at all there, the heights taken from the normals included
        h = h * (1 - blur(covers(cfg["flat"], size), 1.0))
    out = np.empty((size, size, 2), np.uint8)
    out[..., 0] = np.clip(np.round(h / RELIEF_MAX * 127), -127, 127) + 128
    out[..., 1] = round(cfg.get("round", 0.5) * 255)
    return out


def model_triangles(text, base, soso):
    """Triangles of the model's most detailed parts drawn with a base map:
    their corners' positions, and texture coordinates"""
    shader_bases = dict(re.findall(r"=== \[soso\] (.*?) id=.*?\n\s*base\s+= (.*?)\s*\n", soso, re.S))
    shaders = [shader_bases.get(s) == base for s in re.findall(r"^    shader \d+: (.*) \[\w+\]$", text, re.M)]
    detailed = {int(lods.split(",")[-1]) for lods in re.findall(r" lods=([\d,]+)$", text, re.M)}
    xyz, uv = [], []
    for geometry in re.split(r"^    geometry ", text, flags=re.M)[1:]:
        if int(geometry.split(":")[0]) not in detailed:
            continue
        for part in re.split(r"^      part ", geometry, flags=re.M)[1:]:
            if not shaders[int(re.search(r"shader_idx=(\d+)", part).group(1))]:
                continue
            verts = np.array([[float(x) for x in v.split()] for v in re.findall(r"^        v (.*)$", part, re.M)])
            strip = np.array(re.search(r"^        strip (.*)$", part, re.M).group(1).split(), int)
            tris = verts[np.stack([strip[:-2], strip[1:-1], strip[2:]], -1)]
            xyz.append(tris[..., :3])
            uv.append(tris[..., 3:])
    return np.concatenate(xyz), np.concatenate(uv)


def cross(a, b):
    """Twice the area two flat vectors span, by which way round they are"""
    return a[..., 0] * b[..., 1] - a[..., 1] * b[..., 0]


def unrolled(xyz, uv, outlines):
    """Lays the surface inside the outlines out flat, each triangle as near its
    own size and shape as its neighbours let it (as rigid as possible).
    Triangles: texture coordinates, flat coordinates in the model's units, and
    how fast u and v go over the surface"""
    uv = uv - np.floor(uv.mean(1, keepdims=True))  # the texture repeats
    inside = Image.new("L", (1024, 1024))
    for outline in outlines:
        ImageDraw.Draw(inside).polygon([(u * 1024, v * 1024) for u, v in outline], fill=255)
    mid = np.clip((uv.mean(1) * 1024).astype(int), 0, 1023)
    area = cross(uv[:, 1] - uv[:, 0], uv[:, 2] - uv[:, 0])
    keep = (np.asarray(inside)[mid[:, 1], mid[:, 0]] > 0) & (np.abs(area) > 1e-7)
    xyz, uv = xyz[keep], uv[keep]
    # Both halves of a mirrored model share one piece of the texture
    _, first = np.unique(np.sort((uv * 4096).round().astype(int) @ [1, 8192], axis=1), axis=0, return_index=True)
    xyz, uv = xyz[first], uv[first]
    area = cross(uv[:, 1] - uv[:, 0], uv[:, 2] - uv[:, 0])
    # Each triangle's true shape, the same way round as in the texture
    e1, e2 = xyz[:, 1] - xyz[:, 0], xyz[:, 2] - xyz[:, 0]
    length = np.linalg.norm(e1, axis=-1)
    x = (e1 * e2).sum(-1) / length
    y = np.sqrt(np.maximum((e2 * e2).sum(-1) - x * x, 1e-12)) * np.sign(area)
    zero = np.zeros_like(x)
    shape = np.stack([np.stack([zero, zero], -1), np.stack([length, zero], -1), np.stack([x, y], -1)], 1)
    texture = np.stack([uv[:, 1] - uv[:, 0], uv[:, 2] - uv[:, 0]], -1)
    stretch = np.stack([shape[:, 1], shape[:, 2]], -1) @ np.linalg.inv(texture)
    rates = np.sqrt(np.diagonal(np.linalg.inv(stretch.transpose(0, 2, 1) @ stretch), axis1=1, axis2=2))
    _, corner = np.unique((uv.reshape(-1, 2) * 4096).round().astype(int), axis=0, return_inverse=True)
    corner = corner.reshape(-1, 3)
    count = corner.max() + 1
    flat = np.zeros((count, 2))
    flat[corner.ravel()] = uv.reshape(-1, 2) / np.median(rates, 0)
    edges = [(0, 1, 2), (1, 2, 0), (2, 0, 1)]
    cot = np.stack([((shape[:, i] - shape[:, k]) * (shape[:, j] - shape[:, k])).sum(-1)
                    / np.maximum(np.abs(cross(shape[:, i] - shape[:, k], shape[:, j] - shape[:, k])), 1e-9)
                    for i, j, k in edges], -1).clip(0.05, 20)
    lap = np.eye(count) * 1e-9
    for n, (i, j, _) in enumerate(edges):
        a, b, w = corner[:, i], corner[:, j], cot[:, n]
        for p, q, sign in ((a, a, 1), (b, b, 1), (a, b, -1), (b, a, -1)):
            np.add.at(lap, (p, q), sign * w)
    for _ in range(200):
        spin = sum(cot[:, n, None, None] * (flat[corner[:, i]] - flat[corner[:, j]])[:, :, None]
                   * (shape[:, i] - shape[:, j])[:, None] for n, (i, j, _) in enumerate(edges))
        a, b = spin[:, 0, 0] + spin[:, 1, 1], spin[:, 1, 0] - spin[:, 0, 1]
        turn = np.stack([np.stack([a, -b], -1), np.stack([b, a], -1)], 1) / np.maximum(np.hypot(a, b), 1e-12)[:, None, None]
        rhs = flat * 1e-9
        for n, (i, j, _) in enumerate(edges):
            pull = cot[:, n, None] * (turn @ (shape[:, i] - shape[:, j])[..., None])[..., 0]
            np.add.at(rhs, corner[:, i], pull)
            np.add.at(rhs, corner[:, j], -pull)
        flat = np.linalg.solve(lap, rhs)
    return uv, flat[corner], rates


def hexagons(cfg, size, surface=None):
    """Slopes of a shell of hexagonal plates, "across" of them to the texture's
    width: grooves between them, and each tilted a little its own way. On a
    model's surface they keep their shape where the texture is stretched"""
    scale = 4
    full = size * scale
    v, u = (np.mgrid[0:full, 0:full] + 0.5) / full * cfg["across"]
    grid = np.array([1.0, np.sqrt(3)])
    at = np.stack([u, v], -1)
    if surface is not None:
        uv, flat, rates = surface
        plates = cfg["across"] * np.median(rates[:, 0])
        nearest = np.full((full, full), -np.inf)
        turned = np.zeros((full, full, 2, 2), np.float32)
        for corners, laid, rate in zip(uv * full, flat * plates, rates):
            # A margin around each, for the texture's smaller levels
            lo = np.maximum(np.floor(corners.min(0)).astype(int) - 6 * scale, 0)
            hi = np.minimum(np.ceil(corners.max(0)).astype(int) + 6 * scale, full)
            back = np.linalg.inv(np.stack([corners[1] - corners[0], corners[2] - corners[0]], -1))
            y, x = np.mgrid[lo[1]:hi[1], lo[0]:hi[0]] + 0.5
            ab = np.stack([x - corners[0, 0], y - corners[0, 1]], -1) @ back.T
            away = np.minimum(np.minimum(ab[..., 0], ab[..., 1]), 1 - ab.sum(-1)) / np.abs(back).max()
            box = np.s_[lo[1]:hi[1], lo[0]:hi[0]]
            better = away > nearest[box]
            nearest[box] = np.where(better, away, nearest[box])
            warp = np.stack([laid[1] - laid[0], laid[2] - laid[0]], -1) @ back
            at[box] = np.where(better[..., None], ab @ (laid[1:] - laid[0]) + laid[0], at[box])
            turned[box] = np.where(better[..., None, None], warp.T * full / plates * rate[:, None], turned[box])
    # Two offset grids of centres; the nearest one's cell is the hexagon
    near = [np.round((at - o) / grid) * grid + o for o in (np.zeros(2), grid / 2)]
    first = ((at - near[0]) ** 2).sum(-1) < ((at - near[1]) ** 2).sum(-1)
    centre = np.where(first[..., None], near[0], near[1])
    d = np.abs(at - centre)
    edge = 0.5 - np.maximum(d[..., 0], d[..., 0] / 2 + d[..., 1] * np.sqrt(3) / 2)
    # The slope of step() over the groove's width, straight away from the edge
    width = cfg.get("groove", 0.12)
    t = np.clip(edge / width, 0, 1)
    slope = 6 * t * (1 - t) / width * cfg.get("depth", 0.05)
    side = d[..., 0] >= d[..., 0] / 2 + d[..., 1] * np.sqrt(3) / 2
    xy = np.where(side[..., None], [1.0, 0.0], [0.5, np.sqrt(3) / 2]) * np.sign(at - centre) * slope[..., None]
    for i, key in enumerate(((12.9898, 78.233), (39.346, 11.135))):
        xy[..., i] += (np.sin(centre @ np.array(key)) * 43758.5453 % 1 - 0.5) * cfg.get("tilt", 0.05)
    if surface is not None:
        # From the flat layout's axes to the texture's, as the shader reads them
        xy = (turned @ xy[..., None])[..., 0]
    return xy.reshape(size, scale, size, scale, 2).mean((1, 3)).astype(np.float32)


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
        # Painted shell is smooth, told by its colour or else by what it reflects;
        # the machinery in it is not
        if "hue" in cfg["hull"]:
            shell = hue_mask(rgba, 512, cfg["hull"])[..., 0] / 255.0
        else:
            shell = step(0.2, 0.4, blur(reflect, reflect.shape[0] // 256))
        xy *= (1 - (1 - cfg["hull"].get("keep", 0.2)) * resized(shell, (h, w)))[..., None]
    if "contrast" in cfg:
        # Folds only where the paint has them: local contrast of the shading
        lum = blur(rgba[..., :3].mean(-1), rgba.shape[0] // 256)
        soft = blur(lum, rgba.shape[0] // 24)
        local = np.sqrt(blur((lum - soft) ** 2, rgba.shape[0] // 40)) / np.maximum(soft, 0.1)
        lo, hi = cfg["contrast"]
        xy *= (0.15 + 0.85 * step(lo, hi, resized(local, (h, w))))[..., None]
    if "seams" in cfg:
        h, w = size, size
        v, u = (np.mgrid[0:h, 0:w] + 0.5) / size
        xy = seam_normals(rgba, cfg["seams"], size)
    if "ridges" in cfg:
        slope = -np.gradient(ridges(rgba, cfg["ridges"], h), axis=0) * h * cfg["ridges"]["lit"]
        xy = xy + np.stack([np.zeros((h, w), np.float32), resized(slope, (h, w))], -1)
    if "hex" in cfg.get("hull", {}):
        # On the paint alone, not what glows in the same colours
        glow = step(0.6, 0.75, resized(blur(rgba[..., :3].max(-1), rgba.shape[0] // 128), (h, w)))
        on = resized(shell, (h, w)) * (1 - glow)
        if "within" in cfg["hull"]["hex"]:
            # Outlines of the pieces that have them, as u, v
            pieces_on = Image.new("L", (w, h))
            for outline in cfg["hull"]["hex"]["within"]:
                ImageDraw.Draw(pieces_on).polygon([(u0 * w, v0 * h) for u0, v0 in outline], fill=255)
            on = on * np.asarray(pieces_on, np.float32) / 255
        xy = xy + hexagons(cfg["hull"]["hex"], h, cfg["hull"]["hex"].get("surface")) * on[..., None]
    near = np.zeros(rgba.shape[:2], np.float32)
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
    if h < size and ("carve" in cfg or "scuffs" in cfg):
        xy = np.stack([resized(xy[..., i], (size, size)) for i in (0, 1)], -1)
        h, w = size, size
        v, u = (np.mgrid[0:h, 0:w] + 0.5) / size
    if "carve" in cfg:
        carve = np.stack([resized(cfg["carve"][..., i], (h, w)) for i in (0, 1)], -1)
        xy = xy + carve * (1 - step(0.02, 0.2, resized(near, (h, w))))[..., None]
    if "scuffs" in cfg:
        xy = xy + scuffs(rgba, cfg["scuffs"], size)
    for u0, v0, u1, v1 in cfg.get("flat", []):
        # A painted edge that is no shape at all
        away = np.hypot(np.maximum(np.maximum(u0 - u, u - u1), 0), np.maximum(np.maximum(v0 - v, v - v1), 0))
        xy *= step(0.0, 0.03, away)[..., None]
    for cu, cv, ru, rv, *strength in cfg.get("eyes", []):
        # A ball in its socket: rounded out to the rim, then sloping back up to the face
        du, dv = (u - cu) / ru, (v - cv) / rv
        d = np.maximum(np.hypot(du, dv), 1e-3)
        slope = np.where(d < 1, 0.9 * d, -0.6 * np.clip((1.6 - d) / 0.6, 0, 1)) / d
        inside = step(1.9, 1.5, d)[..., None]
        xy = xy * (1 - inside) + np.stack([du, dv], -1) * slope[..., None] * inside * (strength or [1])[0]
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
    ap.add_argument("--relief-size", type=int, default=256)
    ap.add_argument("--no-relief", action="store_true")
    ap.add_argument("--deepbump", help="DeepBump's ONNX model (deepbump256.onnx) for model normals")
    ap.add_argument("--out", required=True)
    ap.add_argument("--preview", help="directory for PNGs of each baked image")
    args = ap.parse_args()

    overrides = json.load(open(args.materials)) if args.materials else {}
    defaults = overrides.pop("defaults", {})
    shapes = list(overrides.pop("shapes", {}).items())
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
                # A lone detail map's own relief, taken from a bump map drawn for it
                for slot in ("base", "primary"):
                    if s[slot] and "bump_from" in overrides.get(s[slot], {}):
                        heights.setdefault(s[slot], (map_path, "bump_from"))
                # The engine shows these on shaders with no bump map; only those asked for
                if s["base"] and not s["bump"] and "grooves" in overrides.get(s["base"], {}):
                    heights.setdefault(s["base"], (map_path, "grooves"))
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
        rgba = dump_bitmap(args.volta, map_path, args.halo_version, cfg.get("bump_from", tag))
        if rgba is None:
            print(f"  skipped {tag}: no pixels", file=sys.stderr)
            continue
        if source == "bump_from":
            source = "normals"
        if source == "grooves":
            groove = painted_grooves(rgba, cfg["grooves"])
            rg = groove_normals(groove, cfg["grooves"], args.normal_size)
            entries.setdefault(tag, []).append((KIND_NORMAL, rg))
            preview(tag, "_normal", np.concatenate([rg, np.full(rg.shape[:2] + (1,), 255, np.uint8)], -1))
            h = 1 - groove
        elif source == "normals":
            h = blur(height_from_normals(rgba, cfg.get("flip_green", False)), cfg.get("blur", 0))
        else:
            h = height_from_brightness(rgba, cfg.get("blur", 1.0))
        if "highpass" in cfg and source != "grooves":
            # Without the broad swells a near-flat map integrates to
            h = h - blur(h, cfg["highpass"])
        if any(k in cfg for k in ("troughs", "scores", "dips", "scuffs")):
            h = normalise(h) * cfg.get("grain", 1.0) + valleys(h.shape[0], cfg)
            # Full range: the marks are the deepest, the rest stays flat
            h = (h - h.min()) / max(h.max() - h.min(), 1e-6)
        elif source != "grooves":
            h = normalise(h)
        if cfg.get("invert"):
            h = 1 - h
        h = cfg.get("base", 0.0) + cfg.get("range", 1.0) * h
        h = np.clip(resample(h, args.height_size), 0, 1)
        if "max_slope" in cfg:
            h = eased(h, cfg["max_slope"], DEPTHS[source])
        if "lit" in cfg:
            # Normals of the new relief, in place of the map's own bump map
            rg = groove_normals(1 - h, {"slope": cfg["lit"] * h.shape[0] / 64}, args.normal_size)
            entries.setdefault(tag, []).append((KIND_NORMAL, rg))
            preview(tag, "_normal", np.concatenate([rg, np.full(rg.shape[:2] + (1,), 255, np.uint8)], -1))
        cones = cone_ratios(h, cone_max)
        rg = (np.clip(np.stack([h, np.sqrt(cones / cone_max)], -1), 0, 1) * 255 + 0.5).astype(np.uint8)
        entries.setdefault(tag, []).append((KIND_HEIGHT, rg))
        print(f"  height  {source:10} {tag}")
        preview(tag, "_height", np.concatenate([rg[..., 0], rg[..., 1]], axis=1))

    for tag, (map_path, multi) in sorted(normals.items()):
        cfg = {**defaults.get("model", {}), **override(tag)}
        if cfg.get("skip"):
            continue
        shape = next((c for pattern, c in shapes if fnmatch.fnmatchcase(tag, pattern)), {})
        if "ridges" in shape:
            cfg["ridges"] = shape["ridges"]
        rgba = dump_bitmap(args.volta, map_path, args.halo_version, tag)
        if rgba is None:
            print(f"  skipped {tag}: no pixels", file=sys.stderr)
            continue
        # Cut-outs are flat cards
        solid = not cfg.get("cutout") and not cfg.get("detail_map")
        if solid:
            deep = carved(rgba, shape, args.normal_size)
            if "cuts" in shape or "folds" in shape:
                cfg["carve"] = carved_normals(deep, shape.get("lit", 0.5))
            if "eyes" in shape:
                cfg["eyes"] = shape["eyes"]
        pixels = dump_bitmap(args.volta, map_path, args.halo_version, multi) if multi and "mirror" in cfg else None
        reflect = None if pixels is None else pixels[..., REFLECT_CHANNEL.get(args.halo_version, 2)]
        hexes = cfg.get("hull", {}).get("hex", {})
        if "model" in hexes:
            # Laid out on the model itself, not its stretched texture
            about = ("--halo-version", args.halo_version, "-c")
            kind = "mode" if args.halo_version == "xbox" else "mod2"
            mesh = volta(args.volta, map_path, *about, kind, "-n", hexes["model"], "--dump-meshes")
            mesh = next(m for m in mesh.split(f"=== [{kind}] ") if m.startswith(hexes["model"] + " id="))
            xyz, uv = model_triangles(mesh, tag, volta(args.volta, map_path, *about, "soso"))
            hexes["surface"] = unrolled(xyz, uv, hexes["within"])
        repeats = DETAIL_REPEATS if cfg.get("detail_map") else 1
        rg = model_normals(rgba, cfg, deepbump, args.normal_size // repeats, reflect)
        rg = np.tile(rg, (repeats, repeats, 1))
        entries.setdefault(tag, []).append((KIND_NORMAL, rg))
        print(f"  normal  {'deepbump' if deepbump else 'brightness':10} {tag}")
        preview(tag, "_normal", np.concatenate([rg, np.full(rg.shape[:2] + (1,), 255, np.uint8)], -1))
        if solid and not args.no_relief:
            entries[tag].append((KIND_RELIEF, shaped(rgba, rg, deep, shape, args.relief_size)))
            preview(tag, "_relief", entries[tag][-1][1][..., 0])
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
