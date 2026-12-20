#!/usr/bin/env python3
"""Make the pictures of the reactions to party messages.

    tools/emoji.py [--font <NotoColorEmoji.ttf>] <emoji>...

Each emoji becomes a square PNG in client/resources/emoji/, named by its code points (`1f62d.png`): the `image` of
its entry in `PartyReactionEmojis` (common/common.hpp). The pictures are the bitmaps of the Noto Color Emoji font
(its CBDT table), so the font must be the bitmap build. Needs fontTools and Pillow.
"""

import argparse
import io
import pathlib
import sys

from fontTools.ttLib import TTFont
from PIL import Image

VARIATION_SELECTOR = 0xFE0F
OUTPUT = pathlib.Path(__file__).resolve().parent.parent / "client" / "resources" / "emoji"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--font", default="/usr/share/fonts/noto/NotoColorEmoji.ttf")
    parser.add_argument("emoji", nargs="+")
    args = parser.parse_args()

    font = TTFont(args.font)
    if "CBDT" not in font:
        sys.exit(f"{args.font} has no bitmaps (CBDT)")
    cmap = font.getBestCmap()
    glyphs = {name: glyph for strike in font["CBDT"].strikeData for name, glyph in strike.items()}
    ligatures = {}
    if "GSUB" in font:
        for lookup in font["GSUB"].table.LookupList.Lookup:
            for subtable in lookup.SubTable:
                subtable = getattr(subtable, "ExtSubTable", subtable)
                for first, entries in getattr(subtable, "ligatures", {}).items():
                    for entry in entries:
                        ligatures[(first, *entry.Component)] = entry.LigGlyph

    OUTPUT.mkdir(parents=True, exist_ok=True)
    for emoji in args.emoji:
        points = [ord(ch) for ch in emoji if ord(ch) != VARIATION_SELECTOR]
        try:
            names = tuple(cmap[point] for point in points)
            name = names[0] if len(names) == 1 else ligatures[names]
            png = glyphs[name].imageData
        except KeyError:
            sys.exit(f"{emoji}: not in {args.font}")
        picture = Image.open(io.BytesIO(png)).convert("RGBA")
        side = max(picture.size)
        square = Image.new("RGBA", (side, side))
        square.paste(picture, ((side - picture.width) // 2, (side - picture.height) // 2))
        path = OUTPUT / ("-".join(f"{point:x}" for point in points) + ".png")
        square.save(path, optimize=True)
        print(f"{emoji} {path.stem}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
