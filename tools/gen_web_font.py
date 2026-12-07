#!/usr/bin/env python3
"""Generate hinted 4-bit anti-aliased DejaVu Sans & DejaVu Sans Mono optical font strikes
for AliBrowser (src/browser/web_font.c).

Strikes included (4-bit grayscale alpha, tight bounding-box packed):
  0: Sans 12px Regular
  1: Sans 14px Regular
  2: Sans 16px Regular
  3: Sans 16px Bold
  4: Sans 24px Bold
  5: Mono 14px Regular

License of source DejaVu fonts: Bitstream Vera / Arev / Public Domain (permissive).
"""
from __future__ import annotations

import os
from pathlib import Path
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
OUT_C = ROOT / "src" / "browser" / "web_font.c"


def find_dejavu_dir() -> Path:
    try:
        import matplotlib
        d = Path(matplotlib.__file__).resolve().parent / "mpl-data" / "fonts" / "ttf"
        if (d / "DejaVuSans.ttf").exists():
            return d
    except Exception:
        pass
    for p in (Path("/usr/share/fonts/truetype/dejavu"), Path("C:/Windows/Fonts")):
        if (p / "DejaVuSans.ttf").exists():
            return p
    raise SystemExit("DejaVuSans.ttf not found (install matplotlib or fonts-dejavu)")


def build_codepoint_list() -> list[int]:
    cps = set()
    # 1. Printable ASCII (0x20..0x7E)
    cps.update(range(0x0020, 0x007F))
    # 2. Latin-1 Supplement (0xA0..0xFF)
    cps.update(range(0x00A0, 0x0100))
    # 3. Polish & Central/Eastern European Latin Extended-A/B
    extra_latin = (
        "ĄąĆćĘęŁłŃńŚśŹźŻż"
        "ČčĎďĚěŇňŘřŠšŤťŮůŽž"
        "ĀāĒēĪīŌōŪūĞğİıŞşŐőŰűĐđ"
        "ȘșȚț"
    )
    cps.update(ord(c) for c in extra_latin)
    # 4. Russian / Cyrillic basic alphabet (А..Я, а..я, Ё, ё)
    cps.add(0x0401)
    cps.add(0x0451)
    cps.update(range(0x0410, 0x0450))
    # 5. Common Greek letters for science/math/electronics (α β γ δ Δ ε λ μ π σ τ φ ω Ω)
    cps.update(ord(c) for c in "αβγδΔελμπστφωΩ")
    # 6. Web Typography, Punctuation, Currency, Math, Arrows & UI Symbols
    symbols = [
        0x2013, 0x2014, 0x2015, 0x2018, 0x2019, 0x201A, 0x201C, 0x201D, 0x201E,
        0x2022, 0x2026, 0x2032, 0x2033, 0x2039, 0x203A, 0x20AC,
        0x2122, 0x2190, 0x2191, 0x2192, 0x2193, 0x2194, 0x21D2,
        0x2212, 0x221E, 0x2248, 0x2260, 0x2264, 0x2265, 0x22C5,
        0x25AA, 0x25B2, 0x25B4, 0x25B6, 0x25B8, 0x25BC, 0x25BE, 0x25CF, 0x25E6,
        0x2605, 0x2606, 0x2665, 0x26A1,
        0x2713, 0x2714, 0x2715, 0x2794, 0xFFFD,
    ]
    cps.update(symbols)
    return sorted(cps)


STRIKES = [
    # (id, css_px, ttf_size, ttf_file, bold_flag, italic_flag, mono_flag)
    (0, 12, 12, "DejaVuSans.ttf",      0, 0, 0),
    (1, 14, 14, "DejaVuSans.ttf",      0, 0, 0),
    (2, 16, 16, "DejaVuSans.ttf",      0, 0, 0),
    (3, 16, 16, "DejaVuSans-Bold.ttf", 1, 0, 0),
    (4, 24, 24, "DejaVuSans-Bold.ttf", 1, 0, 0),
    (5, 14, 14, "DejaVuSansMono.ttf",  0, 0, 1),
]


def rasterize_strike(ttf_path: Path, fallback_path: Path, ttf_px: int, codepoints: list[int]):
    font = ImageFont.truetype(str(ttf_path), ttf_px)
    fallback = ImageFont.truetype(str(fallback_path), ttf_px)
    ascent, descent = font.getmetrics()
    line_h = ascent + descent

    glyph_entries = []
    alpha_pool = bytearray()

    canvas_w, canvas_h = 96, 96
    ox, oy = 16, 16  # baseline at y = oy + ascent

    for cp in codepoints:
        ch = chr(cp)
        use_font = font
        # Check if glyph exists in primary font (e.g. Mono lacks some symbols -> fallback to Sans)
        mask_check = font.getmask(ch, mode="L")
        if cp not in (0x20, 0xA0) and mask_check.size[0] == 0:
            use_font = fallback

        adv_f = use_font.getlength(ch)
        adv = max(1, int(round(adv_f))) if cp not in (0x20, 0xA0) else max(3, int(round(adv_f)))

        img = Image.new("L", (canvas_w, canvas_h), 0)
        drw = ImageDraw.Draw(img)
        u_asc, _ = use_font.getmetrics()
        # Align fallback baseline to primary font's baseline (`oy + ascent`)
        draw_y = oy + (ascent - u_asc)
        drw.text((ox, draw_y), ch, fill=255, font=use_font)

        bbox = img.getbbox()
        if bbox is None or cp in (0x20, 0xA0):
            glyph_entries.append((adv, 0, 0, 0, 0, 0))
            continue

        x0, y0, x1, y1 = bbox
        bw = min(63, x1 - x0)
        bh = min(63, y1 - y0)
        xoff = x0 - ox
        yoff = y0 - oy  # relative to top of line box (where baseline is `y + ascent`)

        off = len(alpha_pool)
        # Pack 2 pixels per byte (high nibble = even idx, low nibble = odd idx) across bw*bh pixels
        nibbles = []
        for py in range(y0, y0 + bh):
            for px in range(x0, x0 + bw):
                v = img.getpixel((px, py))
                # Quantize 0..255 -> 0..15 with gentle rounding
                nibbles.append((v * 15 + 127) // 255)
        if len(nibbles) & 1:
            nibbles.append(0)
        for i in range(0, len(nibbles), 2):
            alpha_pool.append((nibbles[i] << 4) | nibbles[i + 1])

        glyph_entries.append((adv, xoff, yoff, bw, bh, off))

    return ascent, descent, line_h, glyph_entries, bytes(alpha_pool)


def main():
    fdir = find_dejavu_dir()
    cps = build_codepoint_list()
    num_cp = len(cps)
    assert cps[:95] == list(range(0x20, 0x7F)), "First 95 codepoints must be contiguous ASCII 0x20..0x7E"

    # Binary pack format (`WFNT`):
    # Header (16 bytes):
    #   magic[4] = "WFNT"
    #   u16 num_codepoints
    #   u16 num_strikes
    #   u32 cp_table_off
    #   u32 strikes_off
    # cp_table: num_codepoints * u16 (sorted codepoints)
    # strikes_table: num_strikes * 16 bytes:
    #   u8 css_px, u8 ascent, u8 descent, u8 line_h
    #   u8 bold, u8 italic, u8 mono, u8 reserved
    #   u32 glyphs_off   (points to num_codepoints * 8-byte glyph records)
    #   u32 bitmaps_off  (points to 4-bit packed alpha bytes for this strike)
    # glyph record (8 bytes):
    #   u8 adv, s8 xoff, s8 yoff, u8 bw, u8 bh, u8 off_hi, u16 off_lo  (24-bit offset = (off_hi<<16)|off_lo)

    blob = bytearray(16)
    cp_table_off = len(blob)
    for cp in cps:
        blob += struct.pack("<H", cp)
    while len(blob) & 3:
        blob.append(0)

    strikes_off = len(blob)
    blob += bytes(len(STRIKES) * 16)

    fallback_sans = fdir / "DejaVuSans.ttf"
    total_bmp = 0

    for idx, (sid, css_px, ttf_px, fname, bold, italic, mono) in enumerate(STRIKES):
        asc, desc, lh, entries, alpha = rasterize_strike(fdir / fname, fallback_sans, ttf_px, cps)
        assert len(alpha) < (1 << 24), "Strike alpha pool exceeds 16 MB"

        glyphs_off = len(blob)
        for adv, xoff, yoff, bw, bh, off in entries:
            xoff_c = max(-128, min(127, xoff))
            yoff_c = max(-128, min(127, yoff))
            off_hi = (off >> 16) & 0xFF
            off_lo = off & 0xFFFF
            blob += struct.pack("<BbbBBBH", adv, xoff_c, yoff_c, bw, bh, off_hi, off_lo)

        bitmaps_off = len(blob)
        blob += alpha
        while len(blob) & 3:
            blob.append(0)
        total_bmp += len(alpha)

        struct.pack_into(
            "<BBBBBBBBII",
            blob,
            strikes_off + idx * 16,
            css_px, asc, desc, lh,
            bold, italic, mono, 0,
            glyphs_off, bitmaps_off,
        )
        print(f"  Strike {sid}: {fname:24s} {css_px}px (asc={asc}, desc={desc}, lh={lh}) -> alpha={len(alpha):6d} B")

    struct.pack_into("<4sHHII", blob, 0, b"WFNT", num_cp, len(STRIKES), cp_table_off, strikes_off)
    import zlib
    co = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=-15)
    comp = co.compress(bytes(blob)) + co.flush()
    print(f"Total codepoints: {num_cp}, unpacked: {len(blob)} B ({len(blob)/1024:.1f} KB), raw-deflate: {len(comp)} B ({len(comp)/1024:.1f} KB)")

    lines = [
        "/* Auto-generated by tools/gen_web_font.py from open-source DejaVu Sans & DejaVu Sans Mono.",
        "   License: Bitstream Vera / DejaVu permissive license (see LICENSE_DEJAVU).",
        f"   Contains {len(STRIKES)} hinted 4-bit anti-aliased optical strikes across {num_cp} Unicode glyphs.",
        f"   Raw-deflate compressed ({len(comp)} -> {len(blob)} bytes), unpacked once into LAYOUT_ARENA_PHYS. */",
        '#include "hw.h"',
        "",
        f"const u32 web_font_unpacked_len = {len(blob)}u;",
        f"const u32 web_font_deflate_len = {len(comp)}u;",
        "const u8 web_font_deflate[] __attribute__((aligned(4))) = {",
    ]
    for i in range(0, len(comp), 20):
        chunk = comp[i : i + 20]
        lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    lines.append("")
    OUT_C.write_text("\n".join(lines), encoding="utf-8", newline="\n")
    print(f"Wrote {OUT_C}")


if __name__ == "__main__":
    main()
