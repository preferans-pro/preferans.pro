#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Subsets a font of the client to the glyphs it loads and checks the result (client/CMakeLists.txt).

subset_font.py <font> <glyph list> <output> [<family>]
"""
import re
import sys

from fontTools import subset
from fontTools.ttLib import TTFont


def read_glyph_list(path):
    """The grammar of parseGlyphList (client.cpp): hex code points and ranges, '#' starts a comment"""
    codepoints = set()
    with open(path, encoding="utf-8") as lines:
        for number, line in enumerate(lines, 1):
            for token in line.split("#", 1)[0].split():
                match = re.fullmatch(r"([0-9A-Fa-f]+)(?:-([0-9A-Fa-f]+))?", token)
                if not match:
                    sys.exit(f"{path}:{number}: not a code point or a range: {token}")
                codepoints.update(range(int(match[1], 16), int(match[2] or match[1], 16) + 1))
    return codepoints


def missing(font, codepoints):
    """What stb_truetype (raylib) won't find: it reads the last Unicode cmap subtable (stbtt_InitFont)"""
    tables = [t for t in font["cmap"].tables if t.platformID == 0 or (t.platformID == 3 and t.platEncID in (1, 10))]
    found = tables[-1].cmap if tables else {}
    return " ".join(f"U+{cp:04X}" for cp in sorted(codepoints - found.keys()))


def main(source, glyph_list, output, family=None):
    codepoints = read_glyph_list(glyph_list)
    if lacks := missing(TTFont(source), codepoints):
        sys.exit(f"{source} has no glyph for {lacks} (in {glyph_list})")
    options = subset.Options()
    options.layout_features = []  # raylib neither shapes nor kerns
    options.hinting = False  # stb_truetype ignores hints
    options.drop_tables += ["GSUB", "GPOS", "GDEF", "MATH", "gasp"]
    options.name_IDs = ["*"]  # the copyright and the license stay
    options.name_languages = ["*"]
    options.name_legacy = True
    options.glyph_names = False
    font = subset.load_font(source, options)
    subsetter = subset.Subsetter(options)
    subsetter.populate(unicodes=codepoints)
    subsetter.subset(font)
    if family:  # a Modified Version can't carry the original's Reserved Font Name (OFL)
        postscript = family.replace(" ", "")
        for record in font["name"].names:
            if record.nameID in (1, 4, 16):
                record.string = family
            elif record.nameID in (3, 6):
                record.string = postscript
        if "CFF " in font:
            cff = font["CFF "].cff
            cff.fontNames = [postscript]
            cff.topDictIndex[0].FamilyName = cff.topDictIndex[0].FullName = family
    subset.save_font(font, output, options)
    if lacks := missing(TTFont(output), codepoints):
        sys.exit(f"{output} lost {lacks}")


if __name__ == "__main__":
    main(*sys.argv[1:])
