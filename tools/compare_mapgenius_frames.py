#!/usr/bin/env python3
"""Compare aligned Torch and MapGenius screenshots using Pillow."""

import argparse
import json
import math

from PIL import Image, ImageChops, ImageFilter, ImageStat


def crop_frame(image, box):
    if box is None:
        return image.convert("RGB")
    x, y, width, height = box
    if min(x, y) < 0 or min(width, height) <= 0 or x + width > image.width or y + height > image.height:
        raise ValueError("Crop must be inside the image")
    return image.crop((x, y, x + width, y + height)).convert("RGB")


def metrics(reference, torch):
    if reference.size != torch.size:
        raise ValueError("Frames must have identical dimensions after cropping")
    diff = ImageChops.difference(reference, torch)
    stats = ImageStat.Stat(diff)
    blurred = ImageChops.difference(reference.filter(ImageFilter.GaussianBlur(2)),
                                   torch.filter(ImageFilter.GaussianBlur(2)))
    return {
        "size": list(reference.size),
        "mean_absolute_error": sum(stats.mean) / 3,
        "root_mean_square_error": math.sqrt(sum(x * x for x in stats.rms) / 3),
        "blurred_mean_absolute_error": sum(ImageStat.Stat(blurred).mean) / 3,
        "reference_mean_rgb": ImageStat.Stat(reference).mean,
        "torch_mean_rgb": ImageStat.Stat(torch).mean,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference")
    parser.add_argument("torch")
    parser.add_argument("--reference-crop", type=int, nargs=4, metavar=("X", "Y", "W", "H"))
    parser.add_argument("--torch-crop", type=int, nargs=4, metavar=("X", "Y", "W", "H"))
    parser.add_argument("--max-mae", type=float, help="Exit with status 1 if the mean absolute error exceeds this value")
    args = parser.parse_args()
    if args.max_mae is not None and (not math.isfinite(args.max_mae) or args.max_mae < 0):
        parser.error("--max-mae must be a finite nonnegative number")
    try:
        with Image.open(args.reference) as ref, Image.open(args.torch) as torch:
            result = metrics(crop_frame(ref, args.reference_crop), crop_frame(torch, args.torch_crop))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))
    return int(args.max_mae is not None and result["mean_absolute_error"] > args.max_mae)


if __name__ == "__main__":
    raise SystemExit(main())
