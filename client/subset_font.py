#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Subsets a font of the client to the glyphs it loads and checks the result (client/CMakeLists.txt).

subset_font.py <font> <glyph list> <output> [<family>]

An output named .ttf of a font of CFF outlines gets TrueType outlines: the client's FreeType has only the TrueType
driver (client/freetype/).
"""
import re
import sys

from fontTools import subset
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.ttLib import TTFont, newTable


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


def to_truetype(font):
    """The CFF outlines as TrueType ones, their curves within a unit of the font (fontTools' otf2ttf)"""
    order = font.getGlyphOrder()
    glyphs = font.getGlyphSet()
    glyf = newTable("glyf")
    glyf.glyphOrder = order
    glyf.glyphs = {}
    for name in order:
        pen = TTGlyphPen(glyphs)
        glyphs[name].draw(Cu2QuPen(pen, 1.0, reverse_direction=True))
        glyf[name] = pen.glyph()
        glyf[name].recalcBounds(glyf)
    font["loca"] = newTable("loca")
    font["glyf"] = glyf
    del font["CFF "]
    if "VORG" in font:
        del font["VORG"]
    font["head"].glyphDataFormat = 0
    maxp = font["maxp"]
    maxp.tableVersion = 0x00010000
    maxp.maxZones = 1
    for field in ("maxTwilightPoints", "maxStorage", "maxFunctionDefs", "maxInstructionDefs", "maxStackElements",
                  "maxSizeOfInstructions", "maxComponentElements"):
        setattr(maxp, field, 0)
    maxp.recalc(font)  # the points and the contours of the glyphs
    post = font["post"]
    post.formatType = 3.0  # no glyph names
    font.sfntVersion = "\0\1\0\0"


def main(source, glyph_list, output, family=None):
    codepoints = read_glyph_list(glyph_list)
    if lacks := missing(TTFont(source), codepoints):
        sys.exit(f"{source} has no glyph for {lacks} (in {glyph_list})")
    options = subset.Options()
    options.layout_features = []  # raylib neither shapes nor kerns
    options.hinting = False  # stb_truetype ignores hints
    options.drop_tables += ["GSUB", "GPOS", "GDEF", "MATH", "gasp"]
    options.drop_tables.append("FFTM")  # FontForge timestamps, not needed in the subset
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
    if output.endswith(".ttf") and "CFF " in font:
        to_truetype(font)
    subset.save_font(font, output, options)
    if lacks := missing(TTFont(output), codepoints):
        sys.exit(f"{output} lost {lacks}")


if __name__ == "__main__":
    main(*sys.argv[1:])
