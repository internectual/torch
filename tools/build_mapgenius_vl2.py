#!/usr/bin/env python3
"""Bundle MapGenius's generated rendering assets as a Torch-readable VL2.

The source directory is MapGenius's extracted docs/base tree. The optional
installer replaces the archive member atomically after validating the result.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path, PurePosixPath
import subprocess
import shutil
import tempfile
import zipfile


TEXTURE_EXTENSIONS = {".png", ".jpg", ".jpeg", ".bmp", ".gif", ".tga"}


def asset_kind(path: PurePosixPath) -> str | None:
    name = path.as_posix().lower()
    for suffix in (".render.json", ".ktx2", ".webp", ".glb"):
        if name.endswith(suffix):
            return suffix
    if any(part.startswith("@") and "." in part for part in path.parts[:-1]):
        if path.suffix.lower() in TEXTURE_EXTENSIONS:
            return path.suffix.lower()
    return None


def add_tree(root: Path, winners: dict[str, tuple[PurePosixPath, Path]]) -> None:
    for current, dirs, files in os.walk(root):
        dirs.sort()
        files.sort()
        directory = Path(current)
        for filename in files:
            source = directory / filename
            if not source.is_file():
                continue
            relative = PurePosixPath(source.relative_to(root).as_posix())
            if asset_kind(relative):
                winners[relative.as_posix().lower()] = (relative, source)


def uses_meshopt(path: Path) -> bool:
    with path.open("rb") as source:
        header = source.read(20)
        if len(header) < 20 or header[:4] != b"glTF":
            raise RuntimeError(f"invalid GLB header: {path}")
        json_length = int.from_bytes(header[12:16], "little")
        if header[16:20] != b"JSON" or json_length > 64 * 1024 * 1024:
            raise RuntimeError(f"invalid GLB JSON chunk: {path}")
        document = json.loads(source.read(json_length))
    return any(
        "KHR_meshopt_compression" in view.get("extensions", {})
        for view in document.get("bufferViews", [])
    )


def torch_profile(source: Path, relative: PurePosixPath) -> bytes | None:
    """Add MapGenius biome detail declarations to its terrain material profiles."""
    parts = [part.lower() for part in relative.parts]
    if len(parts) < 4 or parts[:2] != ["textures", "terrain"] or not parts[-1].endswith(".render.json"):
        return None
    companion = parts[-2]
    detail = "lush" if companion.startswith("@lushworld.") else (
        "desert" if companion.startswith("@desertworld.") else None
    )
    if detail is None:
        return None
    try:
        profile = json.loads(source.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return None
    if not isinstance(profile, dict):
        return None
    profile.setdefault("terrainDetail", detail)
    return (json.dumps(profile, indent=2, ensure_ascii=False) + "\n").encode("utf-8")


def collect_assets(base: Path, additional_roots: list[Path] | None = None) -> dict[str, tuple[PurePosixPath, Path]]:
    winners: dict[str, tuple[PurePosixPath, Path]] = {}

    # Loose generated assets are the bottom layer.
    for current, dirs, files in os.walk(base):
        directory = Path(current)
        dirs[:] = sorted(name for name in dirs if name != "@vl2")
        files.sort()
        for filename in files:
            source = directory / filename
            if not source.is_file():
                continue
            relative = PurePosixPath(source.relative_to(base).as_posix())
            if asset_kind(relative):
                winners[relative.as_posix().lower()] = (relative, source)

    # Match MapGenius's archive precedence: lexicographically later VL2s win.
    archive_roots = []
    extracted = base / "@vl2"
    if extracted.is_dir():
        for current, dirs, _files in os.walk(extracted):
            dirs.sort()
            archive_roots.extend(
                Path(current) / name for name in dirs if name.lower().endswith(".vl2")
            )
    archive_roots.sort(key=lambda path: (path.name.lower(), path.as_posix().lower()))
    for archive_root in archive_roots:
        add_tree(archive_root, winners)
    for root in additional_roots or []:
        if not root.is_dir():
            raise RuntimeError(f"additional asset directory does not exist: {root}")
        add_tree(root, winners)
    return winners


def write_vl2(base: Path, output: Path, additional_roots: list[Path] | None = None) -> int:
    winners = collect_assets(base, additional_roots)
    output.parent.mkdir(parents=True, exist_ok=True)
    decoder = next(
        (parent / "node_modules/meshoptimizer/meshopt_decoder.mjs"
         for parent in (base, *base.parents)
         if (parent / "node_modules/meshoptimizer/meshopt_decoder.mjs").is_file()),
        None,
    )
    helper = Path(__file__).with_name("decode_mapgenius_glb.mjs")
    with tempfile.TemporaryDirectory(prefix="mapgenius-glb-") as temporary_dir:
        converted = Path(temporary_dir) / "converted.glb"
        with zipfile.ZipFile(output, "w", compression=zipfile.ZIP_STORED, allowZip64=False) as archive:
            for key in sorted(winners):
                relative, source = winners[key]
                if relative.suffix.lower() == ".glb" and uses_meshopt(source):
                    if decoder is None:
                        raise RuntimeError(
                            "MapGenius GLB assets require node_modules/meshoptimizer; "
                            "install the MapGenius checkout's npm dependencies first"
                        )
                    subprocess.run(
                        ["node", str(helper), str(source), str(converted), str(decoder)],
                        check=True,
                    )
                    archive.write(converted, relative.as_posix())
                    converted.unlink()
                else:
                    profile = torch_profile(source, relative)
                    if profile is None:
                        archive.write(source, relative.as_posix())
                    else:
                        archive.writestr(relative.as_posix(), profile)
    with zipfile.ZipFile(output) as archive:
        bad = archive.testzip()
        if bad:
            raise RuntimeError(f"VL2 validation failed at {bad}")
    return len(winners)


def install_in_data_zip(vl2: Path, data_zip: Path, prefix: str) -> str:
    clean_prefix = prefix.replace("\\", "/").strip("/")
    member = f"{clean_prefix + '/' if clean_prefix else ''}base/MapGenius.vl2"
    data_zip = data_zip.resolve()
    fd, temporary_name = tempfile.mkstemp(prefix=".MapGenius-", suffix=".zip", dir=data_zip.parent)
    os.close(fd)
    temporary = Path(temporary_name)
    try:
        with zipfile.ZipFile(data_zip, "r") as original, zipfile.ZipFile(
            temporary, "w", allowZip64=True
        ) as rebuilt:
            for info in original.infolist():
                if info.filename == member:
                    continue
                rebuilt.writestr(info, original.read(info.filename))
            rebuilt.write(vl2, member, compress_type=zipfile.ZIP_STORED)
        with zipfile.ZipFile(temporary, "r") as check:
            if member not in check.namelist():
                raise RuntimeError(f"ZIP is missing {member}")
            bad = check.testzip()
            if bad:
                raise RuntimeError(f"data ZIP validation failed at {bad}")
        os.replace(temporary, data_zip)
    finally:
        temporary.unlink(missing_ok=True)
    return member


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mapgenius_base", type=Path, help="MapGenius docs/base directory")
    parser.add_argument("output", type=Path, help="Output path for MapGenius.vl2")
    parser.add_argument("--install-data-zip", type=Path, help="Atomically add the VL2 under base/ in this data ZIP")
    parser.add_argument("--data-prefix", default="", help="Path inside the data ZIP before base/ (for example t2-linux)")
    parser.add_argument("--additional-assets", type=Path, action="append", default=[],
                        help="Additional extracted asset overlay; repeat to add multiple directories")
    args = parser.parse_args()

    base = args.mapgenius_base.resolve()
    if not base.is_dir():
        parser.error(f"MapGenius asset directory does not exist: {base}")
    output = args.output.resolve()
    count = write_vl2(base, output, [path.resolve() for path in args.additional_assets])
    print(f"Wrote {count:,} assets to {output} ({output.stat().st_size:,} bytes)")
    if args.install_data_zip:
        member = install_in_data_zip(output, args.install_data_zip, args.data_prefix)
        print(f"Installed {member} in {args.install_data_zip}")


if __name__ == "__main__":
    main()
