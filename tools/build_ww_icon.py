#!/usr/bin/env python3
"""Generate Android adaptive + legacy launcher icons from retail Westward_01.data artwork."""
from __future__ import annotations

import argparse
import io
import struct
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

LEGACY_SIZES = {
    "mdpi": 48,
    "hdpi": 72,
    "xhdpi": 96,
    "xxhdpi": 144,
    "xxxhdpi": 192,
}

ADAPTIVE_XML = """<?xml version="1.0" encoding="utf-8"?>
<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">
    <background android:drawable="@drawable/ic_ww_bg"/>
    <foreground android:drawable="@drawable/ic_ww_fg"/>
</adaptive-icon>
"""


def read_data_archive(path: Path) -> dict[str, bytes]:
    raw = path.read_bytes()
    _hdr_sz, count = struct.unpack_from("<II", raw, 0)
    pos = 8
    out: dict[str, bytes] = {}
    for _ in range(count):
        z = raw.index(b"\x00", pos)
        name = raw[pos:z].decode("latin1").replace("\\", "/").lower()
        off, sz = struct.unpack_from("<II", raw, z + 1)
        out[name] = raw[off : off + sz]
        pos = z + 9
    return out


def make_square_crop(im: Image.Image, size: int) -> Image.Image:
    w, h = im.size
    side = min(w, h)
    # Bias slightly upward so sky + valley + covered wagon canyon stay framed nicely
    left = (w - side) // 2
    top = max(0, (h - side) // 4)
    return im.crop((left, top, left + side, top + side)).resize((size, size), Image.Resampling.LANCZOS)


def build_icons(game_dir: Path, res_dir: Path) -> None:
    arch_path = game_dir / "Westward_01.data"
    if not arch_path.is_file():
        raise SystemExit(f"Westward_01.data not found in {game_dir}")

    entries = read_data_archive(arch_path)
    bg_raw = entries.get("assets/graphics/menu/mainmenu_bg.jpg")
    logo_raw = entries.get("assets/graphics/menu/westward_logo.jpg")
    alpha_raw = entries.get("assets/graphics/menu/westward_logo_alpha.png")
    if not bg_raw or not logo_raw or not alpha_raw:
        raise SystemExit("Missing mainmenu_bg.jpg / westward_logo.jpg / westward_logo_alpha.png in Westward_01.data")

    bg_src = Image.open(io.BytesIO(bg_raw)).convert("RGBA")
    logo_rgb = Image.open(io.BytesIO(logo_raw)).convert("RGBA")
    logo_a = Image.open(io.BytesIO(alpha_raw)).convert("L")
    if logo_a.size != logo_rgb.size:
        logo_a = logo_a.resize(logo_rgb.size, Image.Resampling.LANCZOS)
    logo = logo_rgb.copy()
    logo.putalpha(logo_a)
    bbox = logo.getbbox()
    if bbox:
        logo = logo.crop(bbox)

    # 1. Adaptive layers (432x432 px = 108dp @ xxxhdpi; safe zone = center 288x288 px)
    layer_sz = 432
    bg_layer = make_square_crop(bg_src, layer_sz)
    # Subtle warm vignette so the foreground Westward emblem pops
    vig = Image.new("RGBA", (layer_sz, layer_sz), (0, 0, 0, 0))
    vd = ImageDraw.Draw(vig)
    vd.rectangle([0, 0, layer_sz, layer_sz], fill=(42, 24, 10, 48))
    bg_layer = Image.alpha_composite(bg_layer, vig)

    fg_layer = Image.new("RGBA", (layer_sz, layer_sz), (0, 0, 0, 0))
    max_fg = int(layer_sz * 0.64)  # Safely inside 66% adaptive safe zone
    lw, lh = logo.size
    scale = min(max_fg / lw, max_fg / lh)
    nw, nh = max(1, int(round(lw * scale))), max(1, int(round(lh * scale)))
    logo_scaled = logo.resize((nw, nh), Image.Resampling.LANCZOS)

    # Soft dark drop shadow behind emblem
    shadow = Image.new("RGBA", (nw + 24, nh + 24), (0, 0, 0, 0))
    shadow_alpha = logo_scaled.getchannel("A").point(lambda a: int(a * 0.55))
    shadow_fill = Image.new("RGBA", (nw, nh), (20, 10, 4, 255))
    shadow_fill.putalpha(shadow_alpha)
    shadow.paste(shadow_fill, (12, 12))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=6))

    px = (layer_sz - nw) // 2
    py = (layer_sz - nh) // 2
    fg_layer.alpha_composite(shadow, (px - 12, py - 8))
    fg_layer.alpha_composite(logo_scaled, (px, py))

    # Write adaptive resources
    drawable_dir = res_dir / "drawable-nodpi"
    anydpi_dir = res_dir / "mipmap-anydpi-v26"
    drawable_dir.mkdir(parents=True, exist_ok=True)
    anydpi_dir.mkdir(parents=True, exist_ok=True)
    bg_layer.convert("RGB").save(drawable_dir / "ic_ww_bg.png", optimize=True)
    fg_layer.save(drawable_dir / "ic_ww_fg.png", optimize=True)
    (anydpi_dir / "ic_launcher.xml").write_text(ADAPTIVE_XML, encoding="utf-8")
    (anydpi_dir / "ic_launcher_round.xml").write_text(ADAPTIVE_XML, encoding="utf-8")

    # 2. Legacy icons (composite bg + fg, cropped to inner 78% so it fills launcher slots cleanly)
    comp = Image.alpha_composite(bg_layer, fg_layer)
    margin = int(layer_sz * 0.11)
    comp_tight = comp.crop((margin, margin, layer_sz - margin, layer_sz - margin))

    for density, sz in LEGACY_SIZES.items():
        mdir = res_dir / f"mipmap-{density}"
        mdir.mkdir(parents=True, exist_ok=True)

        # Rounded-square standard launcher icon
        sq = comp_tight.resize((sz, sz), Image.Resampling.LANCZOS)
        r_mask = Image.new("L", (sz, sz), 0)
        ImageDraw.Draw(r_mask).rounded_rectangle([0, 0, sz - 1, sz - 1], radius=max(4, sz // 5), fill=255)
        sq.putalpha(r_mask)
        sq.save(mdir / "ic_launcher.png", optimize=True)

        # Circular round launcher icon
        rd = comp_tight.resize((sz, sz), Image.Resampling.LANCZOS)
        c_mask = Image.new("L", (sz, sz), 0)
        ImageDraw.Draw(c_mask).ellipse([0, 0, sz - 1, sz - 1], fill=255)
        rd.putalpha(c_mask)
        rd.save(mdir / "ic_launcher_round.png", optimize=True)

    print(f"[build_ww_icon] Generated adaptive + legacy launcher icons -> {res_dir}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("game_dir", type=Path, help="Retail Westward Windows directory")
    ap.add_argument("res_dir", type=Path, help="Output Android res directory (e.g. inputs/res)")
    args = ap.parse_args()
    build_icons(args.game_dir, args.res_dir)


if __name__ == "__main__":
    main()
