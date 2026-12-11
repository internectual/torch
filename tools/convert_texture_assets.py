#!/usr/bin/env python3
"""Create WebP and KTX2 sibling variants for a legacy texture tree.

The output preserves source-relative paths, so it can be supplied to
build_mapgenius_vl2.py with --additional-assets. Source files are never changed.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import subprocess
import sys


IMAGE_EXTENSIONS = {".png", ".jpg", ".jpeg", ".bmp", ".tga"}
SKIP_PARTS = {"gui", "hud", "fonts", "font"}


def bounded_int(minimum: int, maximum: int):
    def parse(value: str) -> int:
        try:
            parsed = int(value)
        except ValueError as error:
            raise argparse.ArgumentTypeError("expected an integer") from error
        if not minimum <= parsed <= maximum:
            raise argparse.ArgumentTypeError(f"must be between {minimum} and {maximum}")
        return parsed
    return parse


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Legacy asset tree to scan")
    parser.add_argument("output", type=Path, help="Output directory for generated variants")
    parser.add_argument("--webp-quality", type=bounded_int(1, 100), default=82)
    parser.add_argument("--basis-quality", type=bounded_int(1, 255), default=180)
    parser.add_argument("--replace", action="store_true", help="Replace variants already present in output")
    parser.add_argument("--include-ui", action="store_true", help="Include GUI, HUD, and font art")
    args = parser.parse_args()

    source = args.source.resolve()
    output = args.output.resolve()
    if not source.is_dir():
        parser.error(f"source directory does not exist: {source}")
    if output == source or source in output.parents:
        parser.error("output directory must be outside the source tree")
    magick = shutil.which("magick")
    toktx = shutil.which("toktx")
    if not magick or not toktx:
        parser.error("both ImageMagick (magick) and KTX-Software (toktx) are required")

    converted = 0
    skipped = 0
    for path in sorted(source.rglob("*")):
        if not path.is_file() or path.suffix.lower() not in IMAGE_EXTENSIONS:
            continue
        relative = path.relative_to(source)
        if not args.include_ui and any(part.lower() in SKIP_PARTS for part in relative.parts):
            skipped += 1
            continue
        destination = output / relative
        webp = Path(str(destination) + ".webp")
        ktx2 = Path(str(destination) + ".ktx2")
        if (webp.exists() and ktx2.exists() and not args.replace):
            skipped += 1
            continue
        destination.parent.mkdir(parents=True, exist_ok=True)
        if args.replace or not webp.exists():
            subprocess.run([magick, str(path), "-quality", str(args.webp_quality), str(webp)], check=True)
        if args.replace or not ktx2.exists():
            subprocess.run([
                toktx, "--t2", "--encode", "etc1s", "--clevel", "2",
                "--qlevel", str(args.basis_quality), "--assign_oetf", "srgb",
                str(ktx2), str(path),
            ], check=True)
        converted += 1

    print(f"Generated variants for {converted:,} textures; skipped {skipped:,}.")
    print(f"Overlay directory: {output}")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        print(f"Conversion failed while running {error.cmd[0]}", file=sys.stderr)
        raise
