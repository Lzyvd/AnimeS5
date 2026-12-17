#!/usr/bin/env python3
"""AnimeS5 - artwork generator.

Draws the home-screen icon (icon0.png, 512x512) and the 4K background the
console shows while the title is selected and while it starts (pic0/pic1.dds,
3840x2160 BC7).

The BC7 encoder is a self-contained mode-6 implementation: one colour pair per
4x4 block with 4-bit indices, which is the mode the console's loader accepts
and the one that needs no partitioning tables.
"""

import argparse
import math
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

FONT = os.path.join(os.path.dirname(__file__), "..", "assets", "font", "switch_font.ttf")

# The MD3 seed the application uses by default, so the artwork matches the UI.
SEED = (0x67, 0x50, 0xA4)
SEED_LIGHT = (0xCF, 0xBC, 0xFF)
SEED_DARK = (0x38, 0x1E, 0x72)


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


def rounded_rect_mask(size, radius, inset=0):
    """A mask with a rounded square, antialiased by supersampling."""
    scale = 4
    big = Image.new("L", (size * scale, size * scale), 0)
    draw = ImageDraw.Draw(big)
    draw.rounded_rectangle(
        [inset * scale, inset * scale, (size - inset) * scale - 1, (size - inset) * scale - 1],
        radius=radius * scale,
        fill=255,
    )
    return big.resize((size, size), Image.LANCZOS)


def gradient(size, top, bottom, diagonal=True):
    """A vertical (or diagonal) gradient."""
    image = Image.new("RGB", (size, size))
    pixels = image.load()
    for y in range(size):
        for x in range(size):
            if diagonal:
                t = (x + y) / (2.0 * (size - 1))
            else:
                t = y / (size - 1)
            pixels[x, y] = lerp(top, bottom, t)
    return image


def draw_play_glyph(draw, cx, cy, r, fill):
    """A rounded play triangle centred on (cx, cy)."""
    points = [
        (cx - r * 0.42, cy - r * 0.62),
        (cx + r * 0.68, cy),
        (cx - r * 0.42, cy + r * 0.62),
    ]
    draw.polygon(points, fill=fill)
    # Round the corners by drawing circles at each vertex.
    for (px, py) in points:
        draw.ellipse([px - r * 0.12, py - r * 0.12, px + r * 0.12, py + r * 0.12], fill=fill)


def make_icon(size=512):
    """The home-screen tile."""
    base = gradient(size, SEED_LIGHT, SEED_DARK)

    # A soft glow behind the glyph, so the icon reads at a distance.
    glow = Image.new("L", (size, size), 0)
    glow_draw = ImageDraw.Draw(glow)
    glow_draw.ellipse([size * 0.18, size * 0.14, size * 0.82, size * 0.78], fill=150)
    glow = glow.filter(ImageFilter.GaussianBlur(size * 0.09))
    base = Image.composite(Image.new("RGB", (size, size), (255, 255, 255)), base, glow.point(lambda v: v // 3))

    draw = ImageDraw.Draw(base)

    # The danmaku bars: three rounded strokes, the middle one shorter, which is
    # what a danmaku stream looks like in motion.
    bar_x = size * 0.20
    bar_w = size * 0.60
    bar_h = size * 0.055
    for index, (y, width) in enumerate(
        [(0.24, 0.60), (0.34, 0.42), (0.44, 0.52)]
    ):
        x0 = bar_x
        x1 = bar_x + bar_w * (width / 0.60)
        y0 = size * y
        draw.rounded_rectangle(
            [x0, y0, x1, y0 + bar_h], radius=bar_h / 2, fill=(255, 255, 255, 235)
        )

    # The play glyph.
    draw_play_glyph(draw, size * 0.5, size * 0.64, size * 0.19, (255, 255, 255))

    # The wordmark.
    try:
        font = ImageFont.truetype(FONT, int(size * 0.115))
        small = ImageFont.truetype(FONT, int(size * 0.062))
    except OSError:
        font = ImageFont.load_default()
        small = font

    text = "AnimeS5"
    bbox = draw.textbbox((0, 0), text, font=font)
    text_w = bbox[2] - bbox[0]
    draw.text(((size - text_w) / 2, size * 0.865), text, font=font, fill=(255, 255, 255))

    # A rounded mask, so the tile has the corner radius the console expects.
    mask = rounded_rect_mask(size, int(size * 0.22))
    icon = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    icon.paste(base, (0, 0), mask)
    return icon


def make_background(width=3840, height=2160):
    """The 4K background shown while the title is selected and while it starts."""
    # A vertical gradient from the seed's dark tone to near black.
    image = Image.new("RGB", (width, height))
    pixels = image.load()
    for y in range(height):
        t = y / (height - 1)
        colour = lerp(SEED_DARK, (12, 10, 20), t)
        for x in range(width):
            pixels[x, y] = colour

    # A large soft glow in the upper left, where the console's own text sits
    # on the right, so the artwork stays readable.
    glow = Image.new("L", (width, height), 0)
    glow_draw = ImageDraw.Draw(glow)
    glow_draw.ellipse(
        [width * 0.04, height * 0.02, width * 0.62, height * 0.86], fill=120
    )
    glow = glow.filter(ImageFilter.GaussianBlur(width * 0.06))
    image = Image.composite(
        Image.new("RGB", (width, height), SEED), image, glow.point(lambda v: v // 2)
    )

    draw = ImageDraw.Draw(image)

    # A field of danmaku bars drifting across, faint enough not to fight the
    # console's own labels.
    import random

    random.seed(20261213)
    for _ in range(46):
        x = random.uniform(-0.1, 1.0) * width
        y = random.uniform(0.06, 0.94) * height
        length = random.uniform(0.05, 0.22) * width
        thickness = random.uniform(0.004, 0.011) * height
        alpha = random.uniform(18, 62)
        colour = lerp(SEED_LIGHT, (255, 255, 255), random.uniform(0.0, 0.5))
        overlay = Image.new("RGBA", (width, height), (0, 0, 0, 0))
        overlay_draw = ImageDraw.Draw(overlay)
        overlay_draw.rounded_rectangle(
            [x, y, x + length, y + thickness],
            radius=thickness / 2,
            fill=colour + (int(alpha),),
        )
        image = Image.alpha_composite(image.convert("RGBA"), overlay).convert("RGB")

    draw = ImageDraw.Draw(image)

    # The wordmark, placed left of centre so the console's labels stay clear.
    try:
        font = ImageFont.truetype(FONT, int(height * 0.13))
        sub = ImageFont.truetype(FONT, int(height * 0.038))
    except OSError:
        font = ImageFont.load_default()
        sub = font

    title = "AnimeS5"
    draw.text((width * 0.07, height * 0.36), title, font=font, fill=(255, 255, 255))
    draw.text(
        (width * 0.075, height * 0.53),
        "一站式追番弹幕平台",
        font=sub,
        fill=lerp(SEED_LIGHT, (255, 255, 255), 0.35),
    )

    return image


# --------------------------------------------------------------------- BC7 ---

def encode_bc7_mode6(image):
    """Encodes an RGB image to BC7 mode 6 and returns the block payload.

    Mode 6 is the simplest BC7 mode that needs no partition tables: one colour
    pair per 4x4 block and sixteen 4-bit indices. Its 128-bit block is laid out
    least significant bit first:

        bits   0-6    mode, 0b1000000
        bits   7-13   R0   (7 bits)
        bits  14-20   R1
        bits  21-27   G0
        bits  28-34   G1
        bits  35-41   B0
        bits  42-48   B1
        bit   49      P0   (shared by R0/G0/B0)
        bit   50      P1
        bits  51-114  sixteen 4-bit indices
        bits 115-127  zero

    A channel is expanded as ``(value7 << 1) | P``, so the P bit adds the odd
    value the 7-bit field cannot express. Index 0 is the block's anchor and its
    top bit must be zero; when it is not, the endpoints are swapped and every
    index is inverted, which describes the same block.
    """
    array = np.asarray(image.convert("RGB"), dtype=np.float32)
    height, width, _ = array.shape
    if width % 4 != 0 or height % 4 != 0:
        raise ValueError("BC7 needs dimensions that are multiples of 4")

    blocks_x = width // 4
    blocks_y = height // 4
    blocks = array.reshape(blocks_y, 4, blocks_x, 4, 3).transpose(0, 2, 1, 3, 4)
    flat = blocks.reshape(blocks_y * blocks_x, 16, 3)
    count = flat.shape[0]

    # The endpoints start as the block's darkest and brightest pixels, which is
    # robust: a power iteration seeded with a fixed vector collapses to zero on
    # a block whose dominant direction is orthogonal to that seed.
    luminance = flat @ np.array([0.299, 0.587, 0.114], dtype=np.float32)
    rows = np.arange(count)
    endpoint0 = flat[rows, luminance.argmin(axis=1)].copy()
    endpoint1 = flat[rows, luminance.argmax(axis=1)].copy()

    # A flat block has no span; give it one step so the maths stays defined.
    span = np.linalg.norm(endpoint1 - endpoint0, axis=1)
    degenerate = span < 1e-3
    endpoint1[degenerate] = endpoint0[degenerate] + 1.0

    def assign_indices(e0, e1):
        """Projects every pixel onto the endpoint line and picks its index."""
        direction = e1 - e0
        length_squared = np.maximum((direction * direction).sum(axis=1, keepdims=True), 1e-6)
        t = ((flat - e0[:, None, :]) * direction[:, None, :]).sum(axis=2) / length_squared
        return np.clip(t, 0.0, 1.0)

    # Two rounds of alternating refinement: the indices follow the endpoints,
    # then the endpoints are re-fitted to the indices by least squares.
    for _ in range(2):
        t = assign_indices(endpoint0, endpoint1)
        indices = np.rint(t * 15.0).astype(np.uint8)
        used = t.copy()
        t_mean = used.mean(axis=1, keepdims=True)
        pixel_mean = flat.mean(axis=1)
        denominator = ((used - t_mean) ** 2).sum(axis=1, keepdims=True)
        # A block whose pixels all project to one point keeps its endpoints.
        safe = np.where(denominator > 1e-6, denominator, 1.0)
        slope = ((used - t_mean)[:, :, None] * (flat - pixel_mean[:, None, :])).sum(axis=1) / safe
        endpoint0 = pixel_mean - t_mean * slope
        endpoint1 = endpoint0 + slope
        keep = (denominator[:, 0] > 1e-6) & ~degenerate
        endpoint0[~keep] = flat[rows, luminance.argmin(axis=1)][~keep]
        endpoint1[~keep] = flat[rows, luminance.argmax(axis=1)][~keep]

    t = assign_indices(endpoint0, endpoint1)
    indices = np.rint(t * 15.0).astype(np.uint8)

    # The anchor rule: index 0 must be below 8. Swapping the endpoints and
    # inverting every index describes the same block.
    swap = indices[:, 0] >= 8
    if swap.any():
        endpoint0[swap], endpoint1[swap] = endpoint1[swap].copy(), endpoint0[swap].copy()
        indices[swap] = (15 - indices[swap]).astype(np.uint8)

    def quantise(endpoint):
        """Splits a 0..255 colour into 7-bit channels and one shared P bit."""
        value = np.clip(np.rint(endpoint), 0, 255).astype(np.int32)
        # Both P choices are tried; the one with the smaller error wins.
        best_bits = value >> 1
        best_p = np.zeros(value.shape[0], dtype=np.uint32)
        for p in (0, 1):
            bits = np.clip((value - p) >> 1, 0, 127)
            error = np.abs((bits * 2 + p) - value).sum(axis=1)
            current = np.abs((best_bits * 2 + best_p[:, None]) - value).sum(axis=1)
            better = error < current
            best_bits[better] = bits[better]
            best_p[better] = p
        return best_bits.astype(np.uint32), best_p

    bits0, p0 = quantise(endpoint0)
    bits1, p1 = quantise(endpoint1)

    # Pack each block into 128 bits.
    mode = 0b1000000
    out = np.zeros(count, dtype=object)
    for b in range(count):
        block = mode
        block |= int(bits0[b, 0]) << 7
        block |= int(bits1[b, 0]) << 14
        block |= int(bits0[b, 1]) << 21
        block |= int(bits1[b, 1]) << 28
        block |= int(bits0[b, 2]) << 35
        block |= int(bits1[b, 2]) << 42
        block |= int(p0[b]) << 49
        block |= int(p1[b]) << 50
        for i in range(16):
            block |= int(indices[b, i]) << (51 + i * 4)
        out[b] = block

    return b"".join(int(block).to_bytes(16, "little") for block in out)


def decode_bc7_mode6(payload, width, height):
    """Decodes a mode-6 payload back to RGB, used to verify the encoder."""
    blocks_x = width // 4
    blocks_y = height // 4
    expected = blocks_x * blocks_y * 16
    if len(payload) != expected:
        raise ValueError(f"payload is {len(payload)} bytes, expected {expected}")

    # Indexed [by, py, bx, px], which is already the raster order a reshape to
    # (height, width) expects: row = by * 4 + py, column = bx * 4 + px.
    image = np.zeros((blocks_y, 4, blocks_x, 4, 3), dtype=np.uint8)
    palette = np.zeros((16, 3), dtype=np.float32)
    for by in range(blocks_y):
        for bx in range(blocks_x):
            offset = (by * blocks_x + bx) * 16
            block = int.from_bytes(payload[offset:offset + 16], "little")

            mode = block & 0x7F
            if mode != 0b1000000:
                raise ValueError(f"block is not mode 6 (mode bits {bin(mode)})")

            r0 = (block >> 7) & 0x7F
            r1 = (block >> 14) & 0x7F
            g0 = (block >> 21) & 0x7F
            g1 = (block >> 28) & 0x7F
            b0 = (block >> 35) & 0x7F
            b1 = (block >> 42) & 0x7F
            p0 = (block >> 49) & 1
            p1 = (block >> 50) & 1

            e0 = np.array([(r0 << 1) | p0, (g0 << 1) | p0, (b0 << 1) | p0], dtype=np.float32)
            e1 = np.array([(r1 << 1) | p1, (g1 << 1) | p1, (b1 << 1) | p1], dtype=np.float32)
            for i in range(16):
                palette[i] = e0 + (e1 - e0) * (i / 15.0)

            for py in range(4):
                for px in range(4):
                    index = (block >> (51 + (py * 4 + px) * 4)) & 0xF
                    image[by, py, bx, px] = np.clip(np.rint(palette[index]), 0, 255)

    return Image.fromarray(image.reshape(height, width, 3))


def write_dds(path, payload, width, height):
    """Writes a DDS with a DX10 header describing BC7_UNORM."""
    block_size = 16
    linear_size = (width // 4) * (height // 4) * block_size

    flags = 0x1 | 0x2 | 0x4 | 0x1000  # caps, height, width, pixelformat
    header = struct.pack(
        "<4sIIIIIII44s32sIIIII",
        b"DDS ",
        124,          # dwSize
        flags,        # dwFlags
        height,       # dwHeight
        width,        # dwWidth
        linear_size,  # dwPitchOrLinearSize
        1,            # dwDepth
        1,            # dwMipMapCount
        b"\x00" * 44,  # dwReserved1
        # DDS_PIXELFORMAT: size, flags (DDPF_FOURCC), fourCC "DX10", rest 0
        struct.pack("<II4sIIIII", 32, 0x4, b"DX10", 0, 0, 0, 0, 0),
        0x1000,  # dwCaps (DDSCAPS_TEXTURE)
        0, 0, 0, 0,  # dwCaps2..4, dwReserved2
    )

    # DDS_HEADER_DXT10
    dx10 = struct.pack(
        "<IIIII",
        98,  # DXGI_FORMAT_BC7_UNORM
        3,   # D3D10_RESOURCE_DIMENSION_TEXTURE2D
        0,   # miscFlag
        1,   # arraySize
        0,   # miscFlags2
    )

    with open(path, "wb") as handle:
        handle.write(header)
        handle.write(dx10)
        handle.write(payload)


def main():
    parser = argparse.ArgumentParser(description="Generate the AnimeS5 artwork")
    parser.add_argument("--out", default="sce_sys", help="output directory")
    parser.add_argument("--icon-only", action="store_true")
    parser.add_argument("--size", type=int, default=3840)
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)

    icon = make_icon(512)
    icon_path = os.path.join(args.out, "icon0.png")
    icon.save(icon_path)
    print(f"icon0.png  512x512  -> {icon_path}")

    if args.icon_only:
        return 0

    background = make_background(args.size, args.size * 9 // 16)
    source_path = os.path.join(args.out, "background-source.png")
    background.save(source_path)
    print(f"background-source.png  {background.size[0]}x{background.size[1]}  -> {source_path}")

    payload = encode_bc7_mode6(background)
    for name in ("pic0.dds", "pic1.dds"):
        path = os.path.join(args.out, name)
        write_dds(path, payload, background.size[0], background.size[1])
        print(f"{name}  BC7 {background.size[0]}x{background.size[1]}  -> {path}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
