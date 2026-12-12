#!/usr/bin/env python3
"""
Rebuild BiliCTR 128x128 RGBA4444 PICA200 tiled texture atlas into source/ui_atlas_data.h,
then reverse-decode & verify all 15 sprites using the exact citro2d / PICA200 UV mapping.

PICA200 / citro2d V-axis convention (verified against source/thumb.c & source/player.c):
  - Memory tile row ty=0, ly=0 (top of buffer) maps to GPU v = 1.0.
  - Memory tile row ty=15, ly=7 (bottom of buffer) maps to GPU v = 0.0.
  - Therefore:
      Python encoder stores top-down img_y = ty * 8 + ly (matching GX_TRANSFER_FLIP_VERT(0)).
      C atlas_sub_init() sets:
          top    = 1.0f - (y + 0.5f) / 128.0f
          bottom = 1.0f - (y + h - 0.5f) / 128.0f
"""
import math
import re
from pathlib import Path
from PIL import Image, ImageDraw

ATLAS_W = 128
ATLAS_H = 128

SPRITES = [
    ("UI_SPR_TOP_TV",     2,   2, 20, 18),
    ("UI_SPR_REFRESH",   26,   3, 16, 16),
    ("UI_SPR_CAT_RCMD",   2,  28, 16, 16),
    ("UI_SPR_CAT_HOT",   22,  28, 16, 16),
    ("UI_SPR_CAT_HIST",  42,  28, 16, 16),
    ("UI_SPR_CAT_FAV",   62,  28, 16, 16),
    ("UI_SPR_CAT_SET",   82,  28, 16, 16),
    ("UI_SPR_CAT_LATER",102,  28, 16, 16),
    ("UI_SPR_KEY_A",      2,  54, 15, 15),
    ("UI_SPR_KEY_Y",     21,  54, 15, 15),
    ("UI_SPR_KEY_X",     40,  54, 15, 15),
    ("UI_SPR_KEY_LR",    59,  54, 34, 15),
    ("UI_SPR_KEY_DPAD",  97,  54, 15, 15),
    ("UI_SPR_SEEK_NORM",  2,  80, 18, 16),
    ("UI_SPR_SEEK_ACT",  24,  80, 18, 16),
    ("UI_SPR_KEY_B",     46,  80, 15, 15),
]

FONT_5X7 = {
    "A": [
        "00100",
        "01010",
        "10001",
        "10001",
        "11111",
        "10001",
        "10001",
    ],
    "B": [
        "11110",
        "10001",
        "10001",
        "11110",
        "10001",
        "10001",
        "11110",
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


def render_supersampled(w, h, draw_fn, ss=4):
    hi = Image.new("RGBA", (w * ss, h * ss), (0, 0, 0, 0))
    draw_fn(hi, ImageDraw.Draw(hi), ss)
    return hi.resize((w, h), Image.Resampling.LANCZOS)


def draw_glyph_5x7(px, ox, oy, ch, col):
    for ry, row in enumerate(FONT_5X7[ch]):
        for rx, bit in enumerate(row):
            if bit == "1":
                px[ox + rx, oy + ry] = col


def draw_top_tv(img):
    # 20x18 at (2, 2): Bilibili pink TV with tilted antennas, dark screen, white smiling face
    def _fn(hi, d, s):
        pink = (0xFB, 0x72, 0x99, 255)
        dark = (0x18, 0x18, 0x22, 255)
        white = (255, 255, 255, 255)
        # Antennas
        d.line([(5*s, 1*s), (8*s, 5*s)], fill=pink, width=int(1.8*s))
        d.line([(14*s, 1*s), (11*s, 5*s)], fill=pink, width=int(1.8*s))
        # Outer body
        d.rounded_rectangle([1*s, 4*s, 19*s, 16*s], radius=3*s, fill=pink)
        # Inner dark screen
        d.rounded_rectangle([3*s, 6*s, 17*s, 14*s], radius=2*s, fill=dark)
        # White tilted eyes + smile
        d.line([(5.5*s, 9.5*s), (7.5*s, 8.5*s)], fill=white, width=int(1.4*s))
        d.line([(12.5*s, 8.5*s), (14.5*s, 9.5*s)], fill=white, width=int(1.4*s))
        d.arc([7.5*s, 9.5*s, 12.5*s, 13.0*s], start=15, end=165, fill=white, width=int(1.3*s))
        # Feet
        d.rounded_rectangle([3.5*s, 15.5*s, 6.0*s, 17.5*s], radius=1*s, fill=pink)
        d.rounded_rectangle([14.0*s, 15.5*s, 16.5*s, 17.5*s], radius=1*s, fill=pink)

    img.paste(render_supersampled(20, 18, _fn), (2, 2))


def draw_refresh(img):
    # 16x16 at (26, 3): crisp white circular refresh arrow
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        d.arc([2*s, 2*s, 14*s, 14*s], start=40, end=325, fill=white, width=int(2.2*s))
        d.polygon([(10.5*s, 1.0*s), (15.0*s, 2.0*s), (13.2*s, 6.5*s)], fill=white)

    img.paste(render_supersampled(16, 16, _fn), (26, 3))


def draw_cat_rcmd(img):
    # 16x16 at (2, 28): white compass disc + transparent diamond needle cutout
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        clear = (0, 0, 0, 0)
        d.ellipse([1*s, 1*s, 15*s, 15*s], fill=white)
        d.polygon([(11.5*s, 4.5*s), (9.5*s, 9.5*s), (4.5*s, 11.5*s), (6.5*s, 6.5*s)], fill=clear)
        d.ellipse([7.0*s, 7.0*s, 9.0*s, 9.0*s], fill=white)

    img.paste(render_supersampled(16, 16, _fn), (2, 28))


def draw_cat_hot(img):
    # 16x16 at (22, 28): white flame + transparent inner core cutout
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        clear = (0, 0, 0, 0)
        d.ellipse([2.2*s, 5.5*s, 13.8*s, 15.0*s], fill=white)
        d.polygon([(8.2*s, 1.0*s), (13.6*s, 9.5*s), (2.6*s, 9.5*s)], fill=white)
        d.polygon([(4.6*s, 3.5*s), (7.6*s, 8.5*s), (2.4*s, 9.8*s)], fill=white)
        # Transparent inner core
        d.ellipse([5.8*s, 9.5*s, 10.2*s, 13.8*s], fill=clear)
        d.polygon([(8.0*s, 6.8*s), (10.2*s, 11.2*s), (5.8*s, 11.2*s)], fill=clear)

    img.paste(render_supersampled(16, 16, _fn), (22, 28))


def draw_cat_hist(img):
    # 16x16 at (42, 28): white clock face + transparent hour & minute hands cutout
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        clear = (0, 0, 0, 0)
        d.ellipse([1*s, 1*s, 15*s, 15*s], fill=white)
        d.line([(8*s, 4*s), (8*s, 8.2*s), (11.5*s, 10.5*s)], fill=clear, width=int(2.0*s))

    img.paste(render_supersampled(16, 16, _fn), (42, 28))


def draw_cat_fav(img):
    # 16x16 at (62, 28): solid white 5-point star
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        cx, cy = 8.0 * s, 8.3 * s
        pts = []
        for i in range(10):
            ang = -math.pi / 2 + i * math.pi / 5
            rad = (7.2 if i % 2 == 0 else 3.1) * s
            pts.append((cx + rad * math.cos(ang), cy + rad * math.sin(ang)))
        d.polygon(pts, fill=white)

    img.paste(render_supersampled(16, 16, _fn), (62, 28))


def draw_cat_set(img):
    # 16x16 at (82, 28): white 8-tooth gear + transparent center hole
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        clear = (0, 0, 0, 0)
        cx, cy = 8.0 * s, 8.0 * s
        for i in range(8):
            ang = i * math.pi / 4
            tx = cx + 5.8 * s * math.cos(ang)
            ty = cy + 5.8 * s * math.sin(ang)
            d.ellipse([tx - 1.7*s, ty - 1.7*s, tx + 1.7*s, ty + 1.7*s], fill=white)
        d.ellipse([2.8*s, 2.8*s, 13.2*s, 13.2*s], fill=white)
        d.ellipse([5.3*s, 5.3*s, 10.7*s, 10.7*s], fill=clear)

    img.paste(render_supersampled(16, 16, _fn), (82, 28))


def draw_cat_later(img):
    # 16x16 at (102, 28): white bookmark ribbon + transparent bottom V-notch
    def _fn(hi, d, s):
        white = (255, 255, 255, 255)
        clear = (0, 0, 0, 0)
        d.rounded_rectangle([3.0*s, 1.2*s, 13.0*s, 14.8*s], radius=2.0*s, fill=white)
        d.polygon([(3.0*s, 15.0*s), (8.0*s, 10.2*s), (13.0*s, 15.0*s)], fill=clear)

    img.paste(render_supersampled(16, 16, _fn), (102, 28))


def draw_key_circle(img, ox, oy, bg, ch, fg):
    # 15x15 symmetric filled circle + crisp upright 5x7 bitmap letter
    px = img.load()
    cx, cy, r2 = 7.0, 7.0, 7.25 * 7.25
    for dy in range(15):
        for dx in range(15):
            if (dx - cx) ** 2 + (dy - cy) ** 2 <= r2:
                px[ox + dx, oy + dy] = bg
    draw_glyph_5x7(px, ox + 5, oy + 4, ch, fg)


def draw_key_lr(img):
    # 34x15 at (59, 54): two #7C8292 rounded keycaps with dark upright L & R + slash
    ox, oy = 59, 54
    d = ImageDraw.Draw(img)
    px = img.load()
    cap_bg = (0x7C, 0x82, 0x92, 255)
    cap_fg = (0x18, 0x18, 0x20, 255)
    slash_col = (0x94, 0x99, 0xA4, 255)
    d.rounded_rectangle([ox + 0, oy + 1, ox + 12, oy + 13], radius=2, fill=cap_bg)
    draw_glyph_5x7(px, ox + 4, oy + 4, "L", cap_fg)
    # Upright slash "/" from bottom-left to top-right
    for k in range(9):
        sx = ox + 15 + (k * 3) // 8
        sy = oy + 11 - k
        px[sx, sy] = slash_col
    d.rounded_rectangle([ox + 21, oy + 1, ox + 33, oy + 13], radius=2, fill=cap_bg)
    draw_glyph_5x7(px, ox + 25, oy + 4, "R", cap_fg)


def draw_key_dpad(img, ox=97, oy=54, highlight="lr"):
    # 15x15 D-pad with configurable directional highlight ("lr", "ud", "all", "none")
    # Default "lr" highlights left/right arms in Bilibili Pink (#FB7299 -> RGBA4444 #FF7799)
    # with crisp white (#FFFFFF) inward/outward triangular arrows, while keeping up/down
    # arms & center in low-saturation dark gray (#555566 / #444455).
    d = ImageDraw.Draw(img)
    px = img.load()
    col_dim = (0x55, 0x55, 0x66, 255)
    col_center = (0x44, 0x44, 0x55, 255)
    col_hi = (0xFB, 0x72, 0x99, 255)
    col_arrow = (0xFF, 0xFF, 0xFF, 255)

    ud_col = col_hi if highlight in ("ud", "all") else col_dim
    lr_col = col_hi if highlight in ("lr", "all") else col_dim

    # Up & Down arms (dx=5..9, dy=1..4 & 10..13) + muted center block (dx=5..9, dy=5..9)
    d.rectangle([ox + 5, oy + 1, ox + 9, oy + 4], fill=ud_col)
    d.rectangle([ox + 5, oy + 10, ox + 9, oy + 13], fill=ud_col)
    d.rectangle([ox + 5, oy + 5, ox + 9, oy + 9], fill=col_dim)
    d.rectangle([ox + 6, oy + 6, ox + 8, oy + 8], fill=col_center)

    # Left & Right arms (dx=0..4 & 10..14, dy=5..9)
    d.rectangle([ox + 0, oy + 5, ox + 4, oy + 9], fill=lr_col)
    d.rectangle([ox + 10, oy + 5, ox + 14, oy + 9], fill=lr_col)

    # Crisp 3px-tall white directional arrows inside highlighted arms (1:1 pixel aligned)
    if highlight in ("lr", "all"):
        # Left "<" arrow
        for dx, dy in ((1, 7), (2, 6), (2, 7), (2, 8)):
            px[ox + dx, oy + dy] = col_arrow
        # Right ">" arrow (exact mirror)
        for dx, dy in ((13, 7), (12, 6), (12, 7), (12, 8)):
            px[ox + dx, oy + dy] = col_arrow
    if highlight in ("ud", "all"):
        # Up "^" arrow
        for dx, dy in ((7, 2), (6, 3), (7, 3), (8, 3)):
            px[ox + dx, oy + dy] = col_arrow
        # Down "v" arrow
        for dx, dy in ((7, 12), (6, 11), (7, 11), (8, 11)):
            px[ox + dx, oy + dy] = col_arrow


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
    """
    Encode 128x128 RGBA image into PICA200 8x8 Morton Z-order GPU_RGBA4 tiles.
    Matches GX_TRANSFER_FLIP_VERT(0) + citro2d top = 1.0 - (y + 0.5)/H:
    tile memory row (ty*8 + ly) = img_y (top-down), which PICA200 samples at v = 1.0 - y/H.
    """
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
                    y = ty * 8 + ly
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


def verify_header_with_gpu_uv(header_path):
    """
    Re-parse source/ui_atlas_data.h, sample every sprite using the exact
    source/ui.c atlas_sub_init() UV formula + PICA200 hardware V-axis mapping
    (v = 1.0 -> mem_y = 0, v = 0.0 -> mem_y = 127), and assert orientation & integrity.
    """
    text = header_path.read_text(encoding="utf-8")
    vals = [int(h, 16) for h in re.findall(r"0x[0-9A-Fa-f]{4}", text)]
    assert len(vals) == ATLAS_W * ATLAS_H, f"Expected {ATLAS_W * ATLAS_H} u16 values, got {len(vals)}"

    def sample_gpu_uv(u, v):
        sx = min(ATLAS_W - 1, max(0, int(u * ATLAS_W)))
        # PICA200 maps v=1.0 to mem_y=0 and v=0.0 to mem_y=ATLAS_H-1
        mem_y = min(ATLAS_H - 1, max(0, int((1.0 - v) * ATLAS_H)))
        tx, lx = sx // 8, sx % 8
        ty, ly = mem_y // 8, mem_y % 8
        m = (
            (lx & 1)
            | ((ly & 1) << 1)
            | ((lx & 2) << 1)
            | ((ly & 2) << 2)
            | ((lx & 4) << 2)
            | ((ly & 4) << 3)
        )
        v16 = vals[(ty * (ATLAS_W // 8) + tx) * 64 + m]
        return (
            ((v16 >> 12) & 0xF) * 17,
            ((v16 >> 8) & 0xF) * 17,
            ((v16 >> 4) & 0xF) * 17,
            (v16 & 0xF) * 17,
        )

    def sample_sprite(x, y, w, h):
        # Exact source/ui.c atlas_sub_init() UV endpoints
        left   = (x + 0.5) / ATLAS_W
        right  = (x + w - 0.5) / ATLAS_W
        top    = 1.0 - (y + 0.5) / ATLAS_H
        bottom = 1.0 - (y + h - 0.5) / ATLAS_H
        grid = []
        for dy in range(h):
            ty_frac = dy / (h - 1) if h > 1 else 0.0
            v = top + (bottom - top) * ty_frac
            row = []
            for dx in range(w):
                tx_frac = dx / (w - 1) if w > 1 else 0.0
                u = left + (right - left) * tx_frac
                row.append(sample_gpu_uv(u, v))
            grid.append(row)
        return grid

    print("=== Self-Check: Reverse-Decoding source/ui_atlas_data.h via PICA200 UV ===")
    grids = {}
    for name, x, y, w, h in SPRITES:
        g = sample_sprite(x, y, w, h)
        grids[name] = g
        non_empty = sum(1 for row in g for (_, _, _, a) in row if a > 0)
        print(f"  {name:18s} ({x:3d},{y:2d} {w:2d}x{h:2d}): non_transparent = {non_empty:3d} px")
        assert non_empty > 20, f"{name} sampled blank/too few pixels ({non_empty})!"

    def white_row_span(g, rows):
        xs = [
            dx
            for dy in rows
            for dx, (r, gr, b, a) in enumerate(g[dy])
            if a > 200 and r > 220 and gr > 220 and b > 220
        ]
        return (max(xs) - min(xs) + 1) if xs else 0

    # Assertion 2: 'A' upright -> top width < bottom width
    a_top_w = white_row_span(grids["UI_SPR_KEY_A"], [4, 5])
    a_bot_w = white_row_span(grids["UI_SPR_KEY_A"], [9, 10])
    print(f"  [Upright A] top_w={a_top_w}, bot_w={a_bot_w} -> {'PASS' if a_top_w < a_bot_w else 'FAIL'}")
    assert a_top_w < a_bot_w, f"UI_SPR_KEY_A appears upside down! top_w={a_top_w}, bot_w={a_bot_w}"

    # Assertion 3: 'Y' upright -> top width > bottom width
    y_top_w = white_row_span(grids["UI_SPR_KEY_Y"], [4, 5])
    y_bot_w = white_row_span(grids["UI_SPR_KEY_Y"], [9, 10])
    print(f"  [Upright Y] top_w={y_top_w}, bot_w={y_bot_w} -> {'PASS' if y_top_w > y_bot_w else 'FAIL'}")
    assert y_top_w > y_bot_w, f"UI_SPR_KEY_Y appears upside down! top_w={y_top_w}, bot_w={y_bot_w}"

    # Assertion 4: Circle symmetry at top (dy=0, y=54) and bottom (dy=14, y=68)
    for kname in ("UI_SPR_KEY_A", "UI_SPR_KEY_B", "UI_SPR_KEY_Y", "UI_SPR_KEY_X"):
        g = grids[kname]
        top_cnt = sum(1 for (_, _, _, a) in g[0] if a > 200)
        bot_cnt = sum(1 for (_, _, _, a) in g[14] if a > 200)
        print(f"  [Circle Symmetry {kname}] y=54 px={top_cnt}, y=68 px={bot_cnt} -> {'PASS' if top_cnt == bot_cnt and top_cnt > 0 else 'FAIL'}")
        assert top_cnt > 0 and top_cnt == bot_cnt, f"{kname} circle asymmetric/clipped: top={top_cnt}, bot={bot_cnt}"

    # Assertion 5: UI_SPR_KEY_DPAD left/right highlight + up/down muted + exact L/R symmetry
    dg = grids["UI_SPR_KEY_DPAD"]
    l_arm = dg[7][0]
    r_arm = dg[7][14]
    u_arm = dg[2][7]
    d_arm = dg[12][7]
    l_arr = dg[7][1]
    r_arr = dg[7][13]
    assert l_arm == r_arm and l_arm[0] >= 240 and l_arm[1] <= 130 and l_arm[3] == 255, f"DPAD L/R arm not pink: L={l_arm} R={r_arm}"
    assert u_arm == d_arm and u_arm[0] <= 100 and u_arm[3] == 255, f"DPAD U/D arm not muted gray: U={u_arm} D={d_arm}"
    assert l_arr == r_arr == (255, 255, 255, 255), f"DPAD L/R arrow not crisp white: L={l_arr} R={r_arr}"
    for dy in range(15):
        for dx in range(15):
            assert dg[dy][dx] == dg[dy][14 - dx], f"DPAD not L/R symmetric at ({dx},{dy})"
    print("  [DPAD LR Highlight & Symmetry] L/R=pink+white-arrow, U/D=muted-gray -> PASS")

    print("ALL SELF-CHECK ASSERTIONS PASSED!")


def main():
    root = Path(__file__).resolve().parent.parent
    img = Image.new("RGBA", (ATLAS_W, ATLAS_H), (0, 0, 0, 0))

    draw_top_tv(img)
    draw_refresh(img)
    draw_cat_rcmd(img)
    draw_cat_hot(img)
    draw_cat_hist(img)
    draw_cat_fav(img)
    draw_cat_set(img)
    draw_cat_later(img)

    draw_key_circle(img, 2, 54, (0xF2, 0x5D, 0x8E, 255), "A", (255, 255, 255, 255))
    draw_key_circle(img, 21, 54, (0x47, 0xC9, 0x6B, 255), "Y", (255, 255, 255, 255))
    draw_key_circle(img, 40, 54, (0x00, 0xA1, 0xD6, 255), "X", (255, 255, 255, 255))
    draw_key_lr(img)
    draw_key_dpad(img)

    draw_seek_frames(img, root)
    draw_key_circle(img, 46, 80, (0xE8, 0x9B, 0x2D, 255), "B", (255, 255, 255, 255))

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
    verify_header_with_gpu_uv(header_path)


if __name__ == "__main__":
    main()
