#!/usr/bin/env python3
"""Bakes height + cone step maps for parallax occlusion mapping into a sidecar.

Reads the user's own maps through VoltaInfo: each environment shader's bump map
gets a height integrated from its normals, and the two detail maps of a blended
shader get one from their brightness. Per-bitmap overrides come from a JSON file
(see materials.json), keyed by tag path.

The sidecar holds one RG8 image per bitmap (R = height, G = sqrt of the cone
ratio over cone_max), all the same size, base level only:

    'BPLX' u32 version u32 size u32 count f32 cone_max
    count x { u16 name_len, name (utf-8), size*size*2 bytes }

Needs numpy and Pillow.
"""
import argparse
import json
import os
import re
import shlex
import struct
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

CONE_RADIUS = 24  # texels searched around each texel; cones are clamped to it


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


def dump_bitmap(cmd, map_path, version, tag):
    with tempfile.TemporaryDirectory() as tmp:
        text = volta(cmd, map_path, "--halo-version", version, "-c", "bitm", "-n", tag,
                     "--dump-bitmaps", tmp + "/")
        found = re.search(r"wrote (\S.*\.png) \(", text)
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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("maps", nargs="+")
    ap.add_argument("--volta", required=True, help="command that runs VoltaInfo, map path appended")
    ap.add_argument("--halo-version", default="xbox")
    ap.add_argument("--materials", help="per-bitmap overrides (JSON)")
    ap.add_argument("--size", type=int, default=256)
    ap.add_argument("--out", required=True)
    ap.add_argument("--preview", help="directory for PNGs of each baked image")
    args = ap.parse_args()

    overrides = json.load(open(args.materials)) if args.materials else {}
    defaults = overrides.pop("defaults", {})
    cone_max = CONE_RADIUS / args.size

    wanted = {}  # tag -> (map, source)
    for map_path in args.maps:
        for s in parse_senv(volta(args.volta, map_path, "--halo-version", args.halo_version, "-c", "senv")):
            if s["bump"]:
                wanted.setdefault(s["bump"], (map_path, "normals"))
            if s["primary"] and s["secondary"]:
                for slot in ("primary", "secondary"):
                    wanted.setdefault(s[slot], (map_path, "brightness"))
    for tag, cfg in overrides.items():
        if "source" in cfg and tag in wanted:
            wanted[tag] = (wanted[tag][0], cfg["source"])

    entries = []
    for tag, (map_path, source) in sorted(wanted.items()):
        cfg = {**defaults.get(source, {}), **overrides.get(tag, {})}
        if cfg.get("skip"):
            continue
        rgba = dump_bitmap(args.volta, map_path, args.halo_version, tag)
        if rgba is None:
            print(f"  skipped {tag}: no pixels", file=sys.stderr)
            continue
        if source == "normals":
            h = height_from_normals(rgba, cfg.get("flip_green", False))
        else:
            h = height_from_brightness(rgba, cfg.get("blur", 1.0))
        h = normalise(h)
        if cfg.get("invert"):
            h = 1 - h
        h = cfg.get("base", 0.0) + cfg.get("range", 1.0) * h
        h = np.clip(resample(h, args.size), 0, 1)
        cones = cone_ratios(h, cone_max)
        rg = np.stack([h, np.sqrt(cones / cone_max)], -1)
        entries.append((tag, (np.clip(rg, 0, 1) * 255 + 0.5).astype(np.uint8)))
        print(f"  {source:10} {tag}")
        if args.preview:
            os.makedirs(args.preview, exist_ok=True)
            flat = re.sub(r"[^A-Za-z0-9]+", "_", tag)
            preview = np.concatenate([entries[-1][1][..., 0], entries[-1][1][..., 1]], axis=1)
            Image.fromarray(preview).save(os.path.join(args.preview, flat + ".png"))

    with open(args.out, "wb") as f:
        f.write(b"BPLX" + struct.pack("<IIIf", 1, args.size, len(entries), cone_max))
        for tag, rg in entries:
            name = tag.encode()
            f.write(struct.pack("<H", len(name)) + name + rg.tobytes())
    print(f"{len(entries)} images to {args.out}")


if __name__ == "__main__":
    main()
