#!/usr/bin/env python3
"""Builds the blurred 16:9 background images used by the gradient backdrop.

The cover art bundled with the offline snapshot is portrait 2:3.  Stretched
over a 4K television it would look pixelated, so the first entries of the
popular list get a 1280x720 ambient version: cover-cropped, blurred and
slightly darkened.  The app picks the matching file by subject id and falls
back to the live cover when an id has none.
"""
import json
import os
from PIL import Image, ImageEnhance, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA = os.path.join(ROOT, "assets", "data")
OUT = os.path.join(DATA, "backdrops")
WIDTH, HEIGHT = 1280, 720
COUNT = 18


def main():
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(DATA, "offline.json"), encoding="utf-8") as handle:
        snapshot = json.load(handle)

    made = 0
    for item in snapshot.get("popular", [])[:COUNT]:
        url = item.get("image", "")
        if not url.startswith("offline:"):
            continue
        sid = url.split(":", 1)[1]
        cover_path = os.path.join(DATA, "covers", sid + ".jpg")
        if not os.path.exists(cover_path):
            continue
        cover = Image.open(cover_path).convert("RGB")
        # Cover-fit to 16:9, preferring the upper-middle of the poster where
        # character art usually sits.
        scale = max(WIDTH / cover.width, HEIGHT / cover.height)
        resized = cover.resize((round(cover.width * scale), round(cover.height * scale)),
                               Image.LANCZOS)
        left = (resized.width - WIDTH) // 2
        top = int((resized.height - HEIGHT) * 0.32)
        crop = resized.crop((left, max(0, top), left + WIDTH, max(0, top) + HEIGHT))
        blurred = crop.filter(ImageFilter.GaussianBlur(radius=42))
        blurred = ImageEnhance.Brightness(blurred).enhance(0.86)
        out_path = os.path.join(OUT, sid + ".jpg")
        blurred.save(out_path, "JPEG", quality=76, optimize=True)
        made += 1
    print(f"wrote {made} backdrops to {OUT}")


if __name__ == "__main__":
    main()
