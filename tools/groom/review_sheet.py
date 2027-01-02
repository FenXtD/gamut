#!/usr/bin/env python3
"""Lay hair review renders out as one labelled comparison sheet (ADR-2661).

    review_sheet.py out.jpg "Row label" a.ppm b.ppm c.ppm -- "Row label" d.ppm e.ppm f.ppm ...

Rows are separated by `--`; each row starts with its label. Images are scaled to the first
row's height. Needs Pillow.
"""
import sys
from PIL import Image, ImageDraw, ImageFont


def main(argv):
    out, rest = argv[1], argv[2:]
    rows, cur = [], []
    for a in rest + ['--']:
        if a == '--':
            if cur:
                rows.append((cur[0], [Image.open(p).convert('RGB') for p in cur[1:]]))
            cur = []
        else:
            cur.append(a)
    h = max(360, min(640, rows[0][1][0].height))
    pad, label_h = 10, 24
    scaled = [(lab, [im.resize((int(im.width * h / im.height), h), Image.LANCZOS) for im in ims]) for lab, ims in rows]
    width = max(sum(im.width for im in ims) + pad * (len(ims) + 1) for _, ims in scaled)
    sheet = Image.new('RGB', (width, len(scaled) * (h + label_h + pad) + pad), (28, 28, 34))
    d = ImageDraw.Draw(sheet)
    try:
        font = ImageFont.truetype('DejaVuSans.ttf', 15)
    except OSError:
        font = ImageFont.load_default()
    y = pad
    for lab, ims in scaled:
        d.text((pad, y + 3), lab, fill=(225, 225, 230), font=font)
        x = pad
        for im in ims:
            sheet.paste(im, (x, y + label_h))
            x += im.width + pad
        y += h + label_h + pad
    sheet.save(out, quality=88)


if __name__ == '__main__':
    main(sys.argv)
