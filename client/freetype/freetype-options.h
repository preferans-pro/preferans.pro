/*
 * The options of FreeType the client builds with (FT_CONFIG_OPTIONS_H, see client/CMakeLists.txt): FreeType's own,
 * less what its fonts, DejaVu Sans and the icons, both TrueType outlines without hints, never use. Light hinting is the
 * auto-hinter's (`rasterizeGlyphs`), so the bytecode interpreter goes, and of the auto-hinter's scripts the Latin and
 * the Cyrillic stay.
 */
#include <freetype/config/ftoption.h>

#undef FT_CONFIG_OPTION_ADOBE_GLYPH_LIST
#undef FT_CONFIG_OPTION_INCREMENTAL
#undef FT_CONFIG_OPTION_MAC_FONTS
#undef FT_CONFIG_OPTION_POSTSCRIPT_NAMES
#undef FT_CONFIG_OPTION_SVG
#undef FT_CONFIG_OPTION_USE_LZW
#undef FT_CONFIG_OPTION_USE_ZLIB
#undef TT_CONFIG_OPTION_BDF
#undef TT_CONFIG_OPTION_BYTECODE_INTERPRETER
#undef TT_CONFIG_OPTION_COLOR_LAYERS
#undef TT_CONFIG_OPTION_EMBEDDED_BITMAPS
#undef TT_CONFIG_OPTION_GX_VAR_SUPPORT
#undef TT_CONFIG_OPTION_POSTSCRIPT_NAMES
#undef TT_CONFIG_OPTION_SUBPIXEL_HINTING
#undef TT_CONFIG_OPTION_VARC
#undef TT_SUPPORT_COLRV1
#undef TT_SUPPORT_SUBPIXEL_HINTING_MINIMAL
#undef TT_USE_BYTECODE_INTERPRETER
#undef AF_CONFIG_OPTION_CJK
#undef AF_CONFIG_OPTION_INDIC
