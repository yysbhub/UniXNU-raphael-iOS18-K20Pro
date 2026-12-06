#!/usr/bin/env python3
"""Generate anti-aliased 88x88 OS icons (DualBootIcons.h) and a 540x1170 UI preview PNG.

Uses pure Python (math + struct + zlib + re) so it runs in any standard Python 3
environment without third-party dependencies.
"""
import argparse
import math
import re
import struct
import zlib
from pathlib import Path

ICON_SIZE = 88


def parse_apple_bitmap(patch_path: Path):
    """Extract the 193x238 1-bpp Apple bitmap rows from darwinboot-apple-logo.patch."""
    text = patch_path.read_text(encoding="utf-8", errors="replace")
    rows = []
    in_array = False
    for line in text.splitlines():
        if "mAppleLogo[" in line:
            in_array = True
            continue
        if in_array:
            if line.lstrip("+").strip().startswith("};"):
                break
            m = re.findall(r"0x([0-9a-fA-F]{2})", line)
            if m:
                rows.append([int(x, 16) for x in m])
    if len(rows) != 238:
        raise SystemExit(f"Expected 238 Apple bitmap rows, got {len(rows)}")
    return 193, 238, rows


def sample_apple_icon(patch_path: Path):
    """Downsample 193x238 1-bpp Apple bitmap into 88x88 8-bit grayscale with 4x4 box-filter AA."""
    w_src, h_src, rows = parse_apple_bitmap(patch_path)
    target = 74.0  # preserve aspect ratio (~0.81), fit within 74 px height of 88x88 box
    scale = target / float(h_src)
    draw_w = w_src * scale
    draw_h = h_src * scale
    ox = (ICON_SIZE - draw_w) * 0.5
    oy = (ICON_SIZE - draw_h) * 0.5

    def src_px(ix: int, iy: int) -> float:
        if 0 <= ix < w_src and 0 <= iy < h_src:
            b = rows[iy][ix >> 3]
            return 1.0 if (b & (0x80 >> (ix & 7))) else 0.0
        return 0.0

    def bilinear(sx: float, sy: float) -> float:
        x0 = math.floor(sx)
        y0 = math.floor(sy)
        fx = sx - x0
        fy = sy - y0
        c00 = src_px(x0, y0)
        c10 = src_px(x0 + 1, y0)
        c01 = src_px(x0, y0 + 1)
        c11 = src_px(x0 + 1, y0 + 1)
        return (c00 * (1 - fx) * (1 - fy) +
                c10 * fx * (1 - fy) +
                c01 * (1 - fx) * fy +
                c11 * fx * fy)

    out = [0] * (ICON_SIZE * ICON_SIZE)
    sub = 4
    for y in range(ICON_SIZE):
        for x in range(ICON_SIZE):
            acc = 0.0
            for sy in range(sub):
                py = y + (sy + 0.5) / sub
                src_y = (py - oy) / scale - 0.5
                for sx in range(sub):
                    px = x + (sx + 0.5) / sub
                    src_x = (px - ox) / scale - 0.5
                    acc += bilinear(src_x, src_y)
            val = int(round((acc / (sub * sub)) * 255.0))
            out[y * ICON_SIZE + x] = max(0, min(255, val))
    return out


def dist_segment(px: float, py: float, ax: float, ay: float, bx: float, by: float) -> float:
    vx, vy = bx - ax, by - ay
    wx, wy = px - ax, py - ay
    c1 = wx * vx + wy * vy
    if c1 <= 0.0:
        return math.hypot(px - ax, py - ay)
    c2 = vx * vx + vy * vy
    if c2 <= c1:
        return math.hypot(px - bx, py - by)
    t = c1 / c2
    return math.hypot(px - (ax + t * vx), py - (ay + t * vy))


def sample_android_icon():
    """Render classic Android robot head into 88x88 8-bit grayscale using 4x4 supersampling."""
    cx = ICON_SIZE * 0.5
    dome_y = 63.0
    dome_r = 30.0
    eye_dx = 13.0
    eye_y = 48.0
    eye_r = 3.1

    # Antennae at +/- 30 deg from vertical
    ang = math.radians(30.0)
    ant_r1 = 24.0
    ant_r2 = 43.0
    ant_thick = 2.4

    la_x1 = cx - ant_r1 * math.sin(ang)
    la_y1 = dome_y - ant_r1 * math.cos(ang)
    la_x2 = cx - ant_r2 * math.sin(ang)
    la_y2 = dome_y - ant_r2 * math.cos(ang)

    ra_x1 = cx + ant_r1 * math.sin(ang)
    ra_y1 = dome_y - ant_r1 * math.cos(ang)
    ra_x2 = cx + ant_r2 * math.sin(ang)
    ra_y2 = dome_y - ant_r2 * math.cos(ang)

    out = [0] * (ICON_SIZE * ICON_SIZE)
    sub = 4
    for y in range(ICON_SIZE):
        for x in range(ICON_SIZE):
            hits = 0
            for sy in range(sub):
                py = y + (sy + 0.5) / sub
                for sx in range(sub):
                    px = x + (sx + 0.5) / sub
                    in_dome = (py <= dome_y) and ((px - cx) ** 2 + (py - dome_y) ** 2 <= dome_r ** 2)
                    # Subtle bottom lip (2 px rounded corner feel)
                    if (dome_y < py <= dome_y + 2.0) and (abs(px - cx) <= dome_r - (py - dome_y)):
                        in_dome = True
                    in_eye_l = (px - (cx - eye_dx)) ** 2 + (py - eye_y) ** 2 <= eye_r ** 2
                    in_eye_r = (px - (cx + eye_dx)) ** 2 + (py - eye_y) ** 2 <= eye_r ** 2
                    in_ant_l = dist_segment(px, py, la_x1, la_y1, la_x2, la_y2) <= ant_thick
                    in_ant_r = dist_segment(px, py, ra_x1, ra_y1, ra_x2, ra_y2) <= ant_thick
                    if (in_dome or in_ant_l or in_ant_r) and not (in_eye_l or in_eye_r):
                        hits += 1
            out[y * ICON_SIZE + x] = int(round(hits * 255.0 / (sub * sub)))
    return out


def sample_gear_icon():
    """Render clean 8-tooth gear icon into 88x88 8-bit grayscale using 4x4 supersampling."""
    cx = cy = ICON_SIZE * 0.5
    r_inner = 11.5
    r_body = 24.5
    r_outer = 33.5
    out = [0] * (ICON_SIZE * ICON_SIZE)
    sub = 4
    for y in range(ICON_SIZE):
        for x in range(ICON_SIZE):
            hits = 0
            for sy in range(sub):
                py = y + (sy + 0.5) / sub - cy
                for sx in range(sub):
                    px = x + (sx + 0.5) / sub - cx
                    r = math.hypot(px, py)
                    if r < r_inner or r > r_outer:
                        continue
                    if r <= r_body:
                        hits += 1
                        continue
                    theta = math.atan2(py, px)
                    # 8 teeth spaced every pi/4; smooth trapezoidal tooth profile
                    phase = abs(((theta % (math.pi / 4.0)) - (math.pi / 8.0)))
                    t_norm = max(0.0, min(1.0, (r - r_body) / (r_outer - r_body)))
                    half_w = 0.175 * (1.0 - 0.35 * t_norm)
                    if phase <= half_w:
                        hits += 1
            out[y * ICON_SIZE + x] = int(round(hits * 255.0 / (sub * sub)))
    return out


def write_c_header(out_path: Path, apple, android, gear):
    def fmt_arr(name: str, data):
        lines = [f"STATIC CONST UINT8 {name}[DUALBOOT_ICON_SIZE * DUALBOOT_ICON_SIZE] = {{"]
        for i in range(0, len(data), 16):
            chunk = ", ".join(f"0x{b:02x}" for b in data[i:i + 16])
            lines.append(f"  {chunk},")
        lines.append("};")
        return "\n".join(lines)

    content = "\n".join([
        "/**",
        "  Anti-aliased 88x88 grayscale alpha masks for the dual-boot selector UI.",
        "  Generated by tools/raphael/gen-dualboot-icons.py.",
        "**/",
        "#ifndef DUALBOOT_ICONS_H_",
        "#define DUALBOOT_ICONS_H_",
        "",
        f"#define DUALBOOT_ICON_SIZE  {ICON_SIZE}",
        "",
        fmt_arr("mIconApple", apple),
        "",
        fmt_arr("mIconAndroid", android),
        "",
        fmt_arr("mIconGear", gear),
        "",
        "#endif // DUALBOOT_ICONS_H_",
        "",
    ])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(content, encoding="utf-8", newline="\n")


def write_png(path: Path, width: int, height: int, rgb_bytes: bytearray):
    def chunk(tag: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)
        raw.extend(rgb_bytes[y * stride:(y + 1) * stride])
    png = bytearray(b"\x89PNG\r\n\x1a\n")
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(png))


def render_preview(out_png: Path, apple, android, gear):
    """Render an exact 540x1170 half-scale preview of our 1080x2340 portrait UI."""
    W, H = 540, 1170
    bg = (0x07, 0x09, 0x0D)
    buf = bytearray([bg[0], bg[1], bg[2]] * (W * H))

    def blend_px(x: int, y: int, c, a: int):
        if not (0 <= x < W and 0 <= y < H) or a <= 0:
            return
        idx = (y * W + x) * 3
        if a >= 255:
            buf[idx], buf[idx + 1], buf[idx + 2] = c
        else:
            inv = 255 - a
            buf[idx] = (c[0] * a + buf[idx] * inv + 127) // 255
            buf[idx + 1] = (c[1] * a + buf[idx + 1] * inv + 127) // 255
            buf[idx + 2] = (c[2] * a + buf[idx + 2] * inv + 127) // 255

    def fill_rect(x: int, y: int, w: int, h: int, c):
        for yy in range(max(0, y), min(H, y + h)):
            for xx in range(max(0, x), min(W, x + w)):
                idx = (yy * W + xx) * 3
                buf[idx], buf[idx + 1], buf[idx + 2] = c

    def rounded_box(x: int, y: int, w: int, h: int, r: int, border: int, fill_c, border_c):
        for py in range(h):
            dy_top = r - 1 - py if py < r else (py - (h - r) if py >= h - r else -1)
            for px in range(w):
                dx_left = r - 1 - px if px < r else (px - (w - r) if px >= w - r else -1)
                if dx_left >= 0 and dy_top >= 0:
                    d = math.hypot(dx_left + 0.5, dy_top + 0.5)
                    cov = max(0.0, min(1.0, r + 0.5 - d))
                    if cov <= 0.0:
                        continue
                    in_inner = d <= max(0, r - border)
                else:
                    cov = 1.0
                    in_inner = (px >= border and px < w - border and py >= border and py < h - border)
                c = fill_c if in_inner else border_c
                blend_px(x + px, y + py, c, int(round(cov * 255)))

    def draw_icon_half(x: int, y: int, icon, size_dst: int, c):
        # Downsample 88x88 by 2 -> 44x44 for half-scale 540px preview
        for py in range(size_dst):
            sy = py * 2
            for px in range(size_dst):
                sx = px * 2
                a = (icon[sy * ICON_SIZE + sx] + icon[sy * ICON_SIZE + sx + 1] +
                     icon[(sy + 1) * ICON_SIZE + sx] + icon[(sy + 1) * ICON_SIZE + sx + 1]) // 4
                blend_px(x + px, y + py, c, a)

    # Minimal crisp 5x7 ASCII font only for preview PNG label readability
    FONT5X7 = {
        'A': [0x0E,0x11,0x11,0x1F,0x11,0x11,0x11], 'B': [0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E],
        'C': [0x0E,0x11,0x10,0x10,0x10,0x11,0x0E], 'D': [0x1E,0x11,0x11,0x11,0x11,0x11,0x1E],
        'E': [0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F], 'F': [0x1F,0x10,0x10,0x1E,0x10,0x10,0x10],
        'G': [0x0E,0x11,0x10,0x17,0x11,0x11,0x0F],
        'I': [0x0E,0x04,0x04,0x04,0x04,0x04,0x0E], 'K': [0x11,0x12,0x14,0x18,0x14,0x12,0x11],
        'L': [0x10,0x10,0x10,0x10,0x10,0x10,0x1F], 'M': [0x11,0x1B,0x15,0x15,0x11,0x11,0x11],
        'N': [0x11,0x19,0x15,0x13,0x11,0x11,0x11], 'O': [0x0E,0x11,0x11,0x11,0x11,0x11,0x0E],
        'P': [0x1E,0x11,0x11,0x1E,0x10,0x10,0x10], 'Q': [0x0E,0x11,0x11,0x11,0x15,0x12,0x0D],
        'R': [0x1E,0x11,0x11,0x1E,0x14,0x12,0x11], 'S': [0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E],
        'T': [0x1F,0x04,0x04,0x04,0x04,0x04,0x04], 'U': [0x11,0x11,0x11,0x11,0x11,0x11,0x0E],
        'V': [0x11,0x11,0x11,0x11,0x11,0x0A,0x04], 'W': [0x11,0x11,0x11,0x15,0x15,0x1B,0x11],
        'X': [0x11,0x11,0x0A,0x04,0x0A,0x11,0x11], 'Y': [0x11,0x11,0x0A,0x04,0x04,0x04,0x04],
        'a': [0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F], 'b': [0x10,0x10,0x1E,0x11,0x11,0x11,0x1E],
        'c': [0x00,0x00,0x0F,0x10,0x10,0x10,0x0F], 'd': [0x01,0x01,0x0F,0x11,0x11,0x11,0x0F],
        'e': [0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E], 'g': [0x00,0x00,0x0F,0x11,0x0F,0x01,0x0E],
        'h': [0x10,0x10,0x1E,0x11,0x11,0x11,0x11], 'i': [0x04,0x00,0x0C,0x04,0x04,0x04,0x0E],
        'l': [0x0C,0x04,0x04,0x04,0x04,0x04,0x0E], 'm': [0x00,0x00,0x1A,0x15,0x15,0x15,0x15],
        'n': [0x00,0x00,0x1E,0x11,0x11,0x11,0x11], 'o': [0x00,0x00,0x0E,0x11,0x11,0x11,0x0E],
        'p': [0x00,0x00,0x1E,0x11,0x1E,0x10,0x10], 'r': [0x00,0x00,0x16,0x19,0x10,0x10,0x10],
        's': [0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E], 't': [0x08,0x1E,0x08,0x08,0x08,0x09,0x06],
        'u': [0x00,0x00,0x11,0x11,0x11,0x11,0x0F], 'w': [0x00,0x00,0x11,0x15,0x15,0x15,0x0A],
        'y': [0x00,0x00,0x11,0x11,0x0F,0x01,0x0E],
        '0': [0x0E,0x11,0x13,0x15,0x19,0x11,0x0E], '1': [0x04,0x0C,0x04,0x04,0x04,0x04,0x0E],
        '2': [0x0E,0x11,0x01,0x02,0x04,0x08,0x1F], '5': [0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E],
        '7': [0x1F,0x01,0x02,0x04,0x08,0x08,0x08], '8': [0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E],
        '.': [0x00,0x00,0x00,0x00,0x00,0x00,0x04], ':': [0x00,0x04,0x00,0x00,0x00,0x04,0x00],
        '|': [0x04,0x04,0x04,0x04,0x04,0x04,0x04], '/': [0x01,0x02,0x02,0x04,0x08,0x08,0x10],
        '+': [0x00,0x04,0x04,0x1F,0x04,0x04,0x00], '-': [0x00,0x00,0x00,0x1F,0x00,0x00,0x00],
        '>': [0x08,0x04,0x02,0x01,0x02,0x04,0x08], ' ': [0x00]*7,
    }

    def draw_text(x: int, y: int, text: str, scale: int, c, centered_w: int = 0):
        cw = 6 * scale
        tw = len(text) * cw
        sx0 = x + (centered_w - tw) // 2 if centered_w > 0 else x
        for i, ch in enumerate(text):
            g = FONT5X7.get(ch, FONT5X7[' '])
            for r in range(7):
                for col in range(5):
                    if g[r] & (0x10 >> col):
                        fill_rect(sx0 + i * cw + col * scale, y + r * scale, scale, scale, c)

    margin = 45
    inner = W - 2 * margin
    # Header
    draw_text(margin, 150, "REDMI K20 PRO  |  SM8150", 2, (0x7C, 0x85, 0x94), inner)
    draw_text(margin, 192, "K20 Pro DualBoot", 4, (0xF4, 0xF6, 0xFA), inner)
    fill_rect((W - 110) // 2, 240, 55, 3, (0x3D, 0xDC, 0x84))
    fill_rect((W - 110) // 2 + 55, 240, 55, 3, (0x5E, 0x9E, 0xFF))
    draw_text(margin, 260, "Select Operating System", 2, (0x8D, 0x96, 0xA6), inner)

    # Card 1: Android (Selected)
    c1y = 430
    rounded_box(margin, c1y, inner, 100, 14, 2, (0x0E, 0x26, 0x1C), (0x3D, 0xDC, 0x84))
    rounded_box(margin + 18, c1y + 18, 64, 64, 12, 1, (0x0A, 0x1B, 0x14), (0x24, 0x6E, 0x47))
    draw_icon_half(margin + 28, c1y + 28, android, 44, (0x4E, 0xF0, 0x98))
    draw_text(margin + 98, c1y + 28, "Android", 3, (0xF4, 0xF6, 0xFA))
    draw_text(margin + 98, c1y + 58, "Android OS  |  SM8150", 2, (0x8A, 0xC9, 0xA3))
    rounded_box(margin + inner - 114, c1y + 37, 98, 26, 8, 1, (0x16, 0x3C, 0x2A), (0x3D, 0xDC, 0x84))
    draw_text(margin + inner - 106, c1y + 43, "DEFAULT", 2, (0x6E, 0xF7, 0xAD))

    # Card 2: iOS 18.7.8 (Unselected)
    c2y = 550
    rounded_box(margin, c2y, inner, 100, 14, 1, (0x13, 0x17, 0x20), (0x25, 0x2C, 0x3A))
    rounded_box(margin + 18, c2y + 18, 64, 64, 12, 1, (0x1B, 0x20, 0x2C), (0x2E, 0x36, 0x46))
    draw_icon_half(margin + 28, c2y + 26, apple, 44, (0xD2, 0xDA, 0xE6))
    draw_text(margin + 98, c2y + 28, "iOS 18.7.8", 3, (0xE6, 0xEA, 0xF0))
    draw_text(margin + 98, c2y + 58, "Apple iOS  |  Darwin XNU", 2, (0x7C, 0x85, 0x94))

    # Countdown progress bar (7/10 left)
    pby = 930
    rounded_box(margin, pby, inner, 6, 3, 0, (0x1D, 0x23, 0x30), (0x1D, 0x23, 0x30))
    rounded_box(margin, pby, int(inner * 0.7), 6, 3, 0, (0x3D, 0xDC, 0x84), (0x3D, 0xDC, 0x84))

    # Footer
    fill_rect(margin, 956, inner, 1, (0x23, 0x29, 0x35))
    draw_text(margin, 976, "Auto-booting Android in 7 s", 2, (0xF2, 0xF3, 0xF5), inner)
    draw_text(margin, 1012, "Vol+/Vol-: Switch OS | Power: Boot", 2, (0x7C, 0x85, 0x94), inner)

    write_png(out_png, W, H, buf)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--apple-patch", default="patches/darwinboot-apple-logo.patch")
    p.add_argument("--out-header", required=True)
    p.add_argument("--out-preview", default=None)
    a = p.parse_args()

    apple = sample_apple_icon(Path(a.apple_patch))
    android = sample_android_icon()
    gear = sample_gear_icon()
    write_c_header(Path(a.out_header), apple, android, gear)
    if a.out_preview:
        render_preview(Path(a.out_preview), apple, android, gear)
    print(f"Wrote {a.out_header}" + (f" and {a.out_preview}" if a.out_preview else ""))


if __name__ == "__main__":
    main()
