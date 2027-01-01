#!/usr/bin/env python3
"""Builds res/font.bin (format: gfx/font.c) from TrueType fonts.  Needs Pillow; run on the PC, the result is kept
in the repository so that the image build does not.

    python3 tools/mkfont.py res/font.bin
"""
import struct
import subprocess
import sys
import unicodedata

from PIL import Image, ImageDraw, ImageFont

DIR = "/usr/share/fonts/truetype/"
# per face: the main font, then those asked for what it does not have
FACES = [(["dejavu/DejaVuSansCondensed.ttf", "dejavu/DejaVuSans.ttf", "noto/NotoSansThai-Regular.ttf"], 28),
         (["dejavu/DejaVuSansCondensed.ttf", "dejavu/DejaVuSans.ttf", "noto/NotoSansThai-Regular.ttf"], 36),
         (["dejavu/DejaVuSansCondensed-Bold.ttf", "dejavu/DejaVuSans-Bold.ttf", "noto/NotoSansThai-Bold.ttf"], 52)]


def charset():
    chars = set()
    # every letter of ISO 8859-1 .. 16 (Latin, Cyrillic, Arabic, Greek, Hebrew, Thai)
    for part in range(1, 17):
        if part != 12:
            for b in range(0x20, 0x100):
                ch = bytes([b]).decode("iso8859-%d" % part, errors="ignore")
                if ch and ch.isprintable() or ch == "\xa0":
                    chars.add(ord(ch))
    chars |= set(range(0x20, 0x7F))
    # Arabic contextual forms (gfx/shape.c), Arabic digits
    chars |= set(range(0xFE80, 0xFEFD)) | set(range(0x0660, 0x066A))
    # punctuation, arrows and player symbols
    chars |= {0x2013, 0x2014, 0x2018, 0x2019, 0x201A, 0x201C, 0x201D, 0x201E, 0x2022, 0x2026, 0x2039, 0x203A, 0x20AC,
              0x2190, 0x2191, 0x2192, 0x2193, 0x25A0, 0x25B2, 0x25B6, 0x25BC, 0x25C0, 0x275A, 0x25CF, 0x2605, 0x2606,
              0x2713}
    chars |= {0x0490, 0x0491}                          # Ukrainian ge with upturn (DVB text in UTF-8)
    return sorted(chars)


def coverage(path):
    out = subprocess.run(["fc-query", "--format=%{charset}", path], capture_output=True, text=True, check=True).stdout
    have = set()
    for part in out.split():
        a, _, b = part.partition("-")
        have.update(range(int(a, 16), int(b or a, 16) + 1))
    return have


def face(paths, px):
    fonts = [(ImageFont.truetype(DIR + p, px, layout_engine=ImageFont.Layout.BASIC), coverage(DIR + p)) for p in paths]
    ascent, descent = fonts[0][0].getmetrics()
    glyphs, bits, chars, missing = [], bytearray(), [], []
    for cp in charset():
        font = next((f for f, have in fonts if cp in have), None)
        if not font:
            missing.append("U+%04X" % cp)
            continue
        ch = chr(cp)
        mark = unicodedata.category(ch) == "Mn"
        shift = ascent - font.getmetrics()[0]          # one baseline for all the fonts
        x0, y0, x1, y1 = font.getbbox(ch)
        # Arabic joining forms: rounded down, so that neighbours never leave a gap (gfx/font.c adds their edges)
        adv = 0 if mark else int(font.getlength(ch)) if 0xFE70 <= cp <= 0xFEFF or cp == 0x0640 else \
            round(font.getlength(ch))
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        data = b""
        if w and h:
            mask = font.getmask(ch, mode="L")
            w, h = mask.size
            level = [(mask.getpixel((k % w, k // w)) * 3 + 127) // 255 for k in range(w * h)]
            # only the ink: a mark's box reaches down to the baseline, and gfx/font.c stacks marks by their size
            cols = [i for i in range(w) if any(level[i::w])]
            rows = [j for j in range(h) if any(level[j * w:(j + 1) * w])]
            if cols:
                level = [level[j * w + i] for j in range(rows[0], rows[-1] + 1) for i in range(cols[0], cols[-1] + 1)]
                x0, y0 = x0 + cols[0], y0 + rows[0]
                w, h = cols[-1] - cols[0] + 1, rows[-1] - rows[0] + 1
                packed = bytearray((w * h + 3) // 4)
                for k, v in enumerate(level):
                    packed[k >> 2] |= v << (2 * (k & 3))
                data = bytes(packed)
            else:
                w = h = 0
        if mark and x0 + w > 0:                         # a mark is drawn back over its letter
            x0 = -w - 2
        glyphs.append(struct.pack("<HBbbBBBI", cp, adv, max(-128, x0), max(-128, min(127, y0 + shift)), w, h, 0,
                                  len(bits)))
        bits += data
        chars.append(cp)
    if missing:
        print("not in any font (%d px): %s" % (px, " ".join(missing)))
    return ascent + descent, b"".join(glyphs), bytes(bits), len(chars)


def cells():
    """the teletext face, every glyph in a cell of 36 x 42 (gfx/gfx.h).  Monospaced glyphs fill it; narrow letters of
    the proportional fallback (Arabic) are centred, and an Arabic joining form carries its connecting stroke on
    to the cell's edge"""
    cw, ch_ = 36, 42
    names = ["dejavu/DejaVuSansMono.ttf", "dejavu/DejaVuSans.ttf"]
    fonts = [(ImageFont.truetype(DIR + p, 36, layout_engine=ImageFont.Layout.BASIC), coverage(DIR + p)) for p in names]
    ascent, descent = fonts[0][0].getmetrics()
    want = set(range(0x20, 0x7F)) | set(range(0xA0, 0x180)) | set(range(0x384, 0x3CF)) | set(range(0x400, 0x460)) | \
        {0x490, 0x491} | set(range(0x621, 0x64B)) | set(range(0x660, 0x66A)) | \
        set(range(0xFE80, 0xFEFD)) | {0x2013, 0x2014, 0x2016, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x20AC,
                                      0x20AA, 0x2190, 0x2191, 0x2192, 0x2193, 0x25A0}
    glyphs, bits, count = [], bytearray(), 0
    for cp in sorted(want):
        mono = cp in fonts[0][1] and not 0x590 <= cp < 0x700 and not cp >= 0xFE70
        font = fonts[0][0] if mono else fonts[1][0] if cp in fonts[1][1] else None
        if not font:
            continue
        ch = chr(cp)
        adv = font.getlength(ch) or fonts[0][0].getlength("0")
        canvas = Image.new("L", (round(adv), ascent + descent))
        ImageDraw.Draw(canvas).text((0, ascent - font.getmetrics()[0]), ch, font=font, fill=255)
        wide = cw if mono else min(cw, round(adv * 1.4))
        left = (cw - wide) // 2
        cell = Image.new("L", (cw, ch_))
        cell.paste(canvas.resize((wide, ch_), Image.LANCZOS), (left, 0))
        form = unicodedata.decomposition(ch).split(" ")[0]
        if form in ("<initial>", "<medial>") and left > 0:          # joins the letter on its left
            edge = cell.crop((left + 1, 0, left + 2, ch_))
            cell.paste(edge.resize((left + 1, ch_)), (0, 0))
        if form in ("<final>", "<medial>") and left + wide < cw:    # joins the letter on its right
            edge = cell.crop((left + wide - 2, 0, left + wide - 1, ch_))
            cell.paste(edge.resize((cw - left - wide + 1, ch_)), (left + wide - 1, 0))
        x0, y0, x1, y1 = cell.getbbox() or (0, 0, 0, 0)
        w, h = x1 - x0, y1 - y0
        packed = bytearray((w * h + 3) // 4)
        for k in range(w * h):
            packed[k >> 2] |= (cell.getpixel((x0 + k % w, y0 + k // w)) * 3 + 127) // 255 << (2 * (k & 3))
        glyphs.append(struct.pack("<HBbbBBBI", cp, cw, x0, y0, w, h, 0, len(bits)))
        bits += packed
        count += 1
    return ch_, b"".join(glyphs), bytes(bits), count


def main():
    faces = [face(names, px) for names, px in FACES] + [cells()]
    out = bytearray(b"AFN1" + struct.pack("<HH", len(faces), 0))
    pos = len(out) + 12 * len(faces)
    table, body = b"", b""
    for line, glyphs, bits, count in faces:
        table += struct.pack("<HHII", line, count, pos, pos + len(glyphs))
        blob = glyphs + bits
        blob += bytes(-len(blob) % 4)
        body += blob
        pos += len(blob)
    open(sys.argv[1], "wb").write(bytes(out) + table + body)


main()
