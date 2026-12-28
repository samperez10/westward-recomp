#!/usr/bin/env python3
"""Pack Westward retail data files + lifted Harvard image.bin into Android APK assets."""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

SKIP_EXTS = {".exe", ".dll", ".pdb", ".log", ".bak", ".dmp", ".lnk"}
SKIP_NAMES = {"unins000.dat", "unins000.exe", "thumbs.db", "desktop.ini"}


def pack_assets(game_dir: Path, gen_dir: Path, out_dir: Path) -> None:
    if not game_dir.is_dir():
        raise SystemExit(f"Game directory not found: {game_dir}")
    img_src = gen_dir / "exe" / "image.bin"
    if not img_src.is_file():
        raise SystemExit(f"Lifted image.bin not found: {img_src}")

    if out_dir.exists():
        shutil.rmtree(out_dir)
    assets_out = out_dir / "assets"
    exe_out = out_dir / "exe"
    assets_out.mkdir(parents=True, exist_ok=True)
    exe_out.mkdir(parents=True, exist_ok=True)

    # Copy Harvard-architecture image.bin
    shutil.copy2(img_src, exe_out / "image.bin")

    index_lines: list[str] = []
    copied_files = 0
    copied_bytes = 0

    for root in sorted(game_dir.rglob("*")):
        rel = root.relative_to(game_dir)
        rel_posix = rel.as_posix()
        name_low = root.name.lower()
        if root.is_dir():
            index_lines.append(f"D\t{rel_posix}")
            (assets_out / rel).mkdir(parents=True, exist_ok=True)
            continue
        if name_low in SKIP_NAMES or root.suffix.lower() in SKIP_EXTS:
            continue
        dst = assets_out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root, dst)
        sz = dst.stat().st_size
        parent_posix = "" if rel.parent == Path(".") else rel.parent.as_posix()
        index_lines.append(f"F\t{parent_posix}\t{root.name}\t{sz}")
        copied_files += 1
        copied_bytes += sz

    # Sanity-check mandatory Westward archives
    for req in ("Westward_00.zdata", "Westward_01.data", "Westward_02.zdata"):
        if not any((assets_out / p).name.lower() == req.lower() for p in assets_out.iterdir()):
            raise SystemExit(f"Missing required retail archive in {game_dir}: {req}")

    (out_dir / "dir_index.txt").write_text("\n".join(index_lines) + "\n", encoding="utf-8")
    print(
        f"[pack_android_assets] Packed {copied_files} files ({copied_bytes:,}B) + "
        f"image.bin ({img_src.stat().st_size:,}B) + dir_index.txt ({len(index_lines)} entries) -> {out_dir}"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("game_dir", type=Path, help="Retail Westward Windows directory")
    ap.add_argument("gen_dir", type=Path, help="Generated lifted C directory (containing exe/image.bin)")
    ap.add_argument("out_dir", type=Path, help="Output Android asset directory (e.g. inputs/assets/ww)")
    args = ap.parse_args()
    pack_assets(args.game_dir, args.gen_dir, args.out_dir)


if __name__ == "__main__":
    main()
