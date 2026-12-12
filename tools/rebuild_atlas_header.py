#!/usr/bin/env python3
"""
Rebuild BiliCTR 128x128 RGBA4444 PICA200 tiled texture atlas into source/ui_atlas_data.h.
Layout:
  Top bar:
    UI_SPR_TOP_TV   (2,  2, 20x18)
    UI_SPR_REFRESH  (26, 3, 16x16)
  Menu 6-grid (16x16 pure white):
    UI_SPR_CAT_RCMD  (2,   28, 16x16)
    UI_SPR_CAT_HOT   (22,  28, 16x16)
    UI_SPR_CAT_HIST  (42,  28, 16x16)
    UI_SPR_CAT_FAV   (62,  28, 16x16)
    UI_SPR_CAT_SET   (82,  28, 16x16)
    UI_SPR_CAT_LATER (102, 28, 16x16)
  Bottom Old 3DS key badges:
    UI_SPR_KEY_A     (2,  54, 15x15)
    UI_SPR_KEY_Y     (21, 54, 15x15)
    UI_SPR_KEY_X     (40, 54, 15x15)
    UI_SPR_KEY_LR    (59, 54, 34x15)
    UI_SPR_KEY_DPAD  (97, 54, 15x15)
  Seek bar TV slider:
    UI_SPR_SEEK_NORM (2,  80, 18x16)
    UI_SPR_SEEK_ACT  (24, 80, 18x16)
"""
import math
from pathlib import Path
from PIL import Image, ImageDraw

ATLAS_W = 128
ATLAS_H = 128

FONT_5X7 = {
    "A": [
        "01110",
        "10001",
        "10001",
        "11111",
        "10001",
        "10001",
        "10001",
    ],
    "Y": [
        "10001",
        "10001",
        "01010",
        "00100",
        "00100",
        "00100",
        "00100",
    ],
    "X": [
        "10001",
        "10001",
        "01010",
        "00100",
        "01010",
        "10001",
        "10001",
    ],
    "L": [
        "10000",
        "10000",
        "10000",
        "10000",
        "10000",
        "10000",
        "11111",
    ],
    "R": [
        "11110",
        "10001",
        "10001",
        "11110",
        "10100",
        "10010",
        "10001",
    ],
}

SEEK_NORM_MAP = [
    "..##..........##..",
    "..#W#........#W#..",
    "...#W#......#W#...",
    "..##############..",
    ".#WWWWWWWWWWWWWW#.",
    ".#W############W#.",
    ".#W##W######W##W#.",
    ".#W##W######W##W#.",
    ".#W############W#.",
    ".#W#P#W#WW#W#P#W#.",
    ".#W####W##W####W#.",
    ".#W############W#.",
    ".#WWWWWWWWWWWWWW#.",
    ".#WWWWWWWWWWWWWW#.",
    "..##############..",
    "...##........##...",
]

SEEK_ACT_MAP = [
    "..PP..........PP..",
    "..PWP........PWP..",
    "...PWP......PWP...",
    "..PPPPPPPPPPPPPP..",
    ".PWWWWWWWWWWWWWWP.",
    ".PWBBBBBBBBBBBBWP.",
    ".PWBBWBBBBBBWBBWP.",
    ".PWBBWBBBBBBWBBWP.",
    ".PWBBBBBBBBBBBBWP.",
    ".PWB#BWBWWBWB#BWP.",
    ".PWBBBBWBBWBBBBWP.",
    ".PWBBBBBBBBBBBBWP.",
    ".PWWWWWWWWWWWWWWP.",
    ".PWWWWWWWWWWWWWWP.",
    "..PPPPPPPPPPPPPP..",
    "...PP........PP...",
]


def draw_glyph_5x7(px, ox, oy, ch, col):
    rows = FONT_5X7[ch]
    for ry, row in enumerate(rows):
        for rx, bit in enumerate(row):
            if bit == "1":
                px[ox + rx, oy + ry] = col


def draw_top_tv(img):
    # 20x18 at (2, 2)
    ox, oy = 2, 2
    d = ImageDraw.Draw(img)
    pink = (251, 114, 153, 255)
    white = (255, 255, 255, 255)
    # Antennas
    d.line([(ox + 5, oy + 0), (ox + 8, oy + 4)], fill=pink, width=2)
    d.line([(ox + 14, oy + 0), (ox + 11, oy + 4)], fill=pink, width=2)
    # Outer pink TV body
    d.rounded_rectangle([ox + 0, oy + 4, ox + 19, oy + 16], radius=3, fill=pink)
    # White inner screen
    d.rounded_rectangle([ox + 2, oy + 6, ox + 17, oy + 14], radius=2, fill=white)
    # Cute pink tilted eyes & smile
    px = img.load()
    for x, y in [(5, 9), (6, 8), (13, 8), (14, 9), (8, 12), (9, 11), (10, 11), (11, 12)]:
        px[ox + x, oy + y] = pink
    # Feet
    d.rectangle([ox + 3, oy + 16, ox + 5, oy + 17], fill=pink)
    d.rectangle([ox + 14, oy + 16, ox + 16, oy + 17], fill=pink)


def draw_refresh(img):
    # 16x16 at (26, 3)
    ox, oy = 26, 3
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    d.arc([ox + 2, oy + 2, ox + 13, oy + 13], start=35, end=315, fill=white, width=2)
    # Arrowhead at top-right
    d.polygon([(ox + 10, oy + 1), (ox + 14, oy + 2), (ox + 13, oy + 6)], fill=white)


def draw_compass(img):
    # 16x16 at (2, 28)
    ox, oy = 2, 28
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    clear = (0, 0, 0, 0)
    d.ellipse([ox + 1, oy + 1, ox + 14, oy + 14], fill=white)
    # Cut out tilted diamond needle inside
    d.polygon([(ox + 11, oy + 4), (ox + 9, oy + 9), (ox + 4, oy + 11), (ox + 6, oy + 6)], fill=clear)
    # Center dot
    d.ellipse([ox + 7, oy + 7, ox + 8, oy + 8], fill=white)


def draw_flame(img):
    # 16x16 at (22, 28)
    ox, oy = 22, 28
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    clear = (0, 0, 0, 0)
    d.ellipse([ox + 2, oy + 5, ox + 13, oy + 14], fill=white)
    d.polygon([(ox + 8, oy + 1), (ox + 13, oy + 9), (ox + 3, oy + 9)], fill=white)
    d.polygon([(ox + 4, oy + 3), (ox + 7, oy + 8), (ox + 2, oy + 9)], fill=white)
    # Inner flame cutout
    d.ellipse([ox + 6, oy + 9, ox + 9, oy + 13], fill=clear)
    d.polygon([(ox + 8, oy + 6), (ox + 10, oy + 10), (ox + 6, oy + 10)], fill=clear)


def draw_clock(img):
    # 16x16 at (42, 28)
    ox, oy = 42, 28
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    d.ellipse([ox + 1, oy + 1, ox + 14, oy + 14], outline=white, width=2)
    d.line([(ox + 7, oy + 4), (ox + 7, oy + 8), (ox + 11, oy + 10)], fill=white, width=2)


def draw_star(img):
    # 16x16 at (62, 28)
    ox, oy = 62, 28
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    cx, cy = ox + 7.5, oy + 8.0
    pts = []
    for i in range(10):
        ang = -math.pi / 2 + i * math.pi / 5
        rad = 6.8 if i % 2 == 0 else 2.9
        pts.append((cx + rad * math.cos(ang), cy + rad * math.sin(ang)))
    d.polygon(pts, fill=white)


def draw_gear(img):
    # 16x16 at (82, 28)
    ox, oy = 82, 28
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    clear = (0, 0, 0, 0)
    cx, cy = ox + 7.5, oy + 7.5
    for i in range(8):
        ang = i * math.pi / 4
        tx = cx + 5.5 * math.cos(ang)
        ty = cy + 5.5 * math.sin(ang)
        d.ellipse([tx - 1.6, ty - 1.6, tx + 1.6, ty + 1.6], fill=white)
    d.ellipse([ox + 3, oy + 3, ox + 12, oy + 12], fill=white)
    d.ellipse([ox + 5, oy + 5, ox + 10, oy + 10], fill=clear)


def draw_bookmark(img):
    # 16x16 at (102, 28)
    ox, oy = 102, 28
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    clear = (0, 0, 0, 0)
    d.rounded_rectangle([ox + 3, oy + 1, ox + 12, oy + 14], radius=2, fill=white)
    d.polygon([(ox + 3, oy + 14), (ox + 8, oy + 10), (ox + 12, oy + 14)], fill=clear)


def draw_key_circle(img, ox, oy, bg, ch, fg):
    d = ImageDraw.Draw(img)
    d.ellipse([ox, oy, ox + 14, oy + 14], fill=bg)
    draw_glyph_5x7(img.load(), ox + 5, oy + 4, ch, fg)


def draw_key_lr(img):
    # 34x15 at (59, 54)
    ox, oy = 59, 54
    d = ImageDraw.Draw(img)
    px = img.load()
    bg = (0x4A, 0x4E, 0x5A, 255)
    bd = (0x6C, 0x72, 0x80, 255)
    white = (255, 255, 255, 255)
    slash = (0x94, 0x99, 0xA0, 255)
    # L cap (0..12, 1..13)
    d.rounded_rectangle([ox + 0, oy + 1, ox + 12, oy + 13], radius=2, fill=bg, outline=bd, width=1)
    draw_glyph_5x7(px, ox + 4, oy + 4, "L", white)
    # Slash in middle
    d.line([(ox + 15, oy + 11), (ox + 18, oy + 3)], fill=slash, width=1)
    # R cap (21..33, 1..13)
    d.rounded_rectangle([ox + 21, oy + 1, ox + 33, oy + 13], radius=2, fill=bg, outline=bd, width=1)
    draw_glyph_5x7(px, ox + 25, oy + 4, "R", white)


def draw_key_dpad(img):
    # 15x15 at (97, 54)
    ox, oy = 97, 54
    d = ImageDraw.Draw(img)
    fill = (0x94, 0x99, 0xA4, 255)
    hi = (0x68, 0x6E, 0x7A, 255)
    d.rectangle([ox + 5, oy + 1, ox + 9, oy + 13], fill=fill)
    d.rectangle([ox + 1, oy + 5, ox + 13, oy + 9], fill=fill)
    d.rectangle([ox + 6, oy + 6, ox + 8, oy + 8], fill=hi)


def draw_seek_frames(img, root):
    sheet_path = root / "gfx" / "seek_tv_sheet.png"
    if sheet_path.exists():
        sheet = Image.open(sheet_path).convert("RGBA")
        img.paste(sheet.crop((0, 0, 18, 16)), (2, 80))
        img.paste(sheet.crop((18, 0, 36, 16)), (24, 80))
        return

    pal = {
        ".": (0, 0, 0, 0),
        "#": (0x22, 0x22, 0x2E, 255),
        "W": (0xFF, 0xFF, 0xFF, 255),
        "P": (0xFB, 0x72, 0x99, 255),
        "B": (0x00, 0xA1, 0xD6, 255),
    }
    px = img.load()
    for ox, rows in [(2, SEEK_NORM_MAP), (24, SEEK_ACT_MAP)]:
        for y, row in enumerate(rows):
            for x, ch in enumerate(row):
                px[ox + x, 80 + y] = pal[ch]


def encode_pica200_rgba4(img):
    px = img.load()
    out = [0] * (ATLAS_W * ATLAS_H)
    tiles_x = ATLAS_W // 8
    tiles_y = ATLAS_H // 8
    for ty in range(tiles_y):
        for tx in range(tiles_x):
            base = (ty * tiles_x + tx) * 64
            for ly in range(8):
                for lx in range(8):
                    x = tx * 8 + lx
                    # PICA200 bottom-up Y-flip
                    y = (ATLAS_H - 1) - (ty * 8 + ly)
                    r, g, b, a = px[x, y]
                    val = ((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (a >> 4)
                    m = (
                        (lx & 1)
                        | ((ly & 1) << 1)
                        | ((lx & 2) << 1)
                        | ((ly & 2) << 2)
                        | ((lx & 4) << 2)
                        | ((ly & 4) << 3)
                    )
                    out[base + m] = val
    return out


def main():
    root = Path(__file__).resolve().parent.parent
    img = Image.new("RGBA", (ATLAS_W, ATLAS_H), (0, 0, 0, 0))

    draw_top_tv(img)
    draw_refresh(img)
    draw_compass(img)
    draw_flame(img)
    draw_clock(img)
    draw_star(img)
    draw_gear(img)
    draw_bookmark(img)

    draw_key_circle(img, 2, 54, (0xF2, 0x5D, 0x8E, 255), "A", (255, 255, 255, 255))
    draw_key_circle(img, 21, 54, (0x47, 0xC9, 0x6B, 255), "Y", (255, 255, 255, 255))
    draw_key_circle(img, 40, 54, (0xF6, 0xC3, 0x43, 255), "X", (0x18, 0x18, 0x20, 255))
    draw_key_lr(img)
    draw_key_dpad(img)

    draw_seek_frames(img, root)

    vals = encode_pica200_rgba4(img)
    assert len(vals) == ATLAS_W * ATLAS_H

    header_path = root / "source" / "ui_atlas_data.h"
    lines = [
        "#ifndef UI_ATLAS_DATA_H",
        "#define UI_ATLAS_DATA_H",
        "",
        "#include <3ds.h>",
        "",
        f"#define UI_ATLAS_W {ATLAS_W}",
        f"#define UI_ATLAS_H {ATLAS_H}",
        "",
        "static const u16 s_ui_atlas_rgba4444[UI_ATLAS_W * UI_ATLAS_H] = {",
    ]
    for i in range(0, len(vals), 12):
        chunk = ",".join(f"0x{v:04X}" for v in vals[i : i + 12])
        comma = "," if i + 12 < len(vals) else ""
        lines.append(f"\t{chunk}{comma}")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* UI_ATLAS_DATA_H */")
    lines.append("")

    header_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote {header_path}: {len(vals)} u16 values ({len(vals) * 2} bytes)")


if __name__ == "__main__":
    main()
