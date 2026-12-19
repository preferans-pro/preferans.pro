# SPDX-License-Identifier: AGPL-3.0-only
"""Focused regression: python3 tests/test_time_notice.py.

Compile the production notice renderer and anchor with lightweight drawing stubs.
Uses clang++ and fontTools; no client build, browser or pytest fixtures.
Text advances use production's hhea ascent-minus-descent normalization. These
nominal metrics do not reproduce FreeType's 1/64-pixel sizing or light hinting.
"""

from pathlib import Path
import json
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "client/src/client.cpp").read_text()
HEADER = (ROOT / "client/src/client.hpp").read_text()


def function(name):
    match = re.search(r"(?:\[\[nodiscard\]\] )?auto " + name + r"\(", SOURCE)
    assert match, name
    start = SOURCE.index("{", match.end())
    depth, end = 1, start + 1
    while depth:
        depth += (SOURCE[end] == "{") - (SOURCE[end] == "}")
        end += 1
    return SOURCE[match.start():end]


def declaration(name, source=SOURCE):
    match = re.search(r"(?:inline constexpr|static constexpr|const|static const|auto) "
                      r"(?:auto )?" + name + r"\s*=[^;]+;", source)
    assert match, name
    return match.group()


class TimeNoticeRendering(unittest.TestCase):
    def test_foreground_render_order(self):
        frame = function("updateDrawFrame")
        self.assertEqual(frame.count("drawTimeNotice();"), 1)
        notice = frame.index("drawTimeNotice();")
        for draw in (
            "drawWhistingOrMiserMenu", "drawHowToPlayMenu", "drawBiddingMenu", "drawMiserCards",
            "drawMyHand", "drawOfferButton", "drawRightHand", "drawLeftHand", "drawInitialDealAnimation",
            "drawPlayedCards", "drawTrickCollections", "drawPendingTalonReveal", "drawTalonTransfers",
            "drawTalonDiscards", "drawScoreSheetButton", "drawLastTrickOrTalon", "drawPracticeBadge",
            "drawDealerBadge", "drawHandshakeOfferButton", "drawGamePause",
        ):
            with self.subTest(draw=draw):
                self.assertLess(notice, frame.index(draw + "("))
        self.assertIn("drawPassGameTalon();", function("drawPlayedCards"))

    def test_initial_deal_suppression_and_opacity(self):
        notice = function("drawTimeNotice")
        self.assertRegex(notice[:notice.index("const auto alpha")],
                         r"if \([^;]*or isInitialDealAnimating\(\)\) \{\s*return;")
        self.assertIn("std::min((now - notice.since) / 0.2, (notice.until - now) / 0.5)", notice)
        self.assertIn("ctx().localizeText(notice.title)", notice)
        self.assertIn("ctx().localizeText(notice.text)", notice)

    def test_natural_sizes_and_fixed_anchor_only(self):
        notice = function("drawNoticeBox")
        for name, value in (
            ("titleSize", "ctx().fontSizeM()"), ("textSize", "ctx().fontSizeS()"),
            ("iconSize", "fontSize(icons)"), ("padX", "titleExtent.y * 0.6f"),
            ("padY", "titleExtent.y * 0.3f"), ("iconGap", "titleExtent.y * 0.35f"),
            ("lineGap", "std::empty(text) ? 0.f : titleExtent.y * 0.1f"),
            ("width", "std::max(headW, textExtent.x) + padX * 2.f"),
            ("height", "padY * 2.f + titleExtent.y + lineGap + textExtent.y"),
        ):
            with self.subTest(name=name):
                self.assertIn(f"const auto {name} = {value};", notice)
        self.assertNotRegex(notice, r"\b(compact|scale|headScale|timeArea)\b")
        self.assertIn("isTimeNotice ? timeNoticeTop() : centerY - height * 0.5f + rise", notice)
        self.assertIn("const bool isTimeNotice = false", notice)
        anchor = function("timeNoticeTop")
        self.assertNotRegex(anchor, r"bidding|offer|pendingTalon|playSlots|Feather|0\.18f")
        for obsolete in ("timeNoticeArea", "timeNoticeLayout", "noticeDimensions", "CompactNoticePadY"):
            self.assertNotIn(obsolete, SOURCE)

    @unittest.skipUnless(shutil.which("clang++"), "clang++ is needed for the geometry check")
    def test_production_renderer_geometry(self):
        from fontTools.ttLib import TTFont

        constants = HEADER[HEADER.index("inline constexpr auto VirtualW"):
                           HEADER.index("inline constexpr auto SettingsIcon")]
        cols, rows = re.search(r"BidTable = std::array<std::array<std::string_view, (\d+)>, (\d+)>", HEADER).groups()
        constants += f"\ninline constexpr std::array<std::array<int, {cols}>, {rows}> BidTable{{}};\n"
        constants += "\n".join(declaration(name, HEADER) for name in (
            "BidCellW", "BidCellH", "BidGap", "BidRows", "BidCols", "BidMenuW", "BidMenuH", "BidOriginX", "BidOriginY",
        ))
        constants += "\n" + "\n".join(declaration(name) for name in (
            "FontSizeS", "FontSizeM", "FontSizeL", "FontSizeXL", "NoticeRim", "NoticeShadowX", "NoticeShadowY", "TimeNoticeGap",
        ))
        constants += "\nnamespace layout {\n" + "\n".join(declaration(name) for name in (
            "PrimaryH", "Gap", "IconGap", "DialogW",
        )) + "\n}\n"
        offers_start = SOURCE.index("namespace offerUi {")
        offers = SOURCE[offers_start:SOURCE.index("} // namespace offerUi", offers_start)]
        constants += "namespace offerUi {\n" + declaration("Top", offers) + "\n}\n"
        words = {}
        for name in ("BonusTimeRunning", "NoBonusTimeLeft", "LoseOnTimeWarning"):
            words[name] = re.search(r'PREF_X\(\s*' + name + r'\s*,\s*"([^"]*)"\s*,\s*"([^"]*)"\s*,\s*"([^"]*)"',
                                    HEADER.replace("\\\n", "")).groups()
        samples = [(words["BonusTimeRunning"][i], "") for i in range(3)]
        samples += list(zip(words["NoBonusTimeLeft"], words["LoseOnTimeWarning"]))
        texts = sorted({"10", "Ag"} | {text for sample in samples for text in sample if text})
        rasterizer = function("rasterizeGlyphs")
        self.assertIn("header->Ascender - header->Descender", rasterizer)
        self.assertIn("static_cast<float>(size) * static_cast<float>(face->units_per_EM) / height", rasterizer)
        with TTFont(ROOT / "client/resources/fonts/DejaVuSans.ttf") as font:
            cmap = font.getBestCmap()
            # rasterizeGlyphs uses em = size * unitsPerEm / height: unitsPerEm cancels
            # when scaling hmtx advances. Dividing by unitsPerEm alone overstates them.
            height = font["hhea"].ascent - font["hhea"].descent
            metrics = "struct FontMetric { std::string text; float advance; int gaps; };\n"
            metrics += f"const std::array<FontMetric, {len(texts)}> fontMetrics{{{{\n"
            for text in texts:
                advance = sum(font["hmtx"].metrics[cmap[ord(c)]][0] for c in text) / height
                metrics += "{" + json.dumps(text, ensure_ascii=False) + f", {advance:.9f}f, {len(text) - 1}" + "},\n"
            metrics += "}};\n"
        metrics += "const std::array<std::pair<std::string, std::string>, 6> samples{{\n"
        metrics += "\n".join("{" + json.dumps(title, ensure_ascii=False) + "," + json.dumps(text, ensure_ascii=False) + "},"
                              for title, text in samples) + "\n}};\n"
        preamble = r"""
        #include <algorithm>
        #include <array>
        #include <cassert>
        #include <cmath>
        #include <concepts>
        #include <functional>
        #include <iostream>
        #include <string>
        #include <string_view>
        #include <utility>
        #include <vector>
        namespace r {
            struct Vector2 { float x, y; };
            struct Rectangle { float x, y, width, height; };
            struct Color { static Color Black() { return {}; } };
        }
        """
        stubs = r"""
        struct TextDraw { int font; std::string text; r::Vector2 pos; float size, spacing; };
        std::vector<TextDraw> textDraws;
        std::vector<r::Rectangle> fills;
        namespace r {
            struct Font {
                int kind; float nativeSize;
                Vector2 MeasureText(std::string_view text, float size, float spacing) const {
                    if (kind == 3) return {size, size}; // square icon; its original size is 47
                    for (const auto& metric : fontMetrics)
                        if (metric.text == text) return {metric.advance * size + metric.gaps * spacing, size};
                    assert(text.empty()); return {};
                }
                void DrawText(std::string_view text, Vector2 pos, float size, float spacing, Color) const {
                    textDraws.push_back({kind, std::string{text}, pos, size, spacing});
                }
            };
        }
        struct Context {
            r::Font fontM{1, FontSizeM}, fontS{2, FontSizeS}, fontAwesome{3, FontSizeM - 1};
            struct { bool isVisible = false; } bidding, miserCardsPanel, offerPopUp;
            struct { bool isVisible = false, isCountering = false; } offerButton;
            bool allPass = false, flyingTalon = false, pendingTalon = false;
            float fontSizeM() const { return FontSizeM; }
            float fontSizeS() const { return FontSizeS; }
            float fontSizeL() const { return FontSizeL; }
        } context;
        Context& ctx() { return context; }
        float fontSize(const r::Font& font) { return font.nativeSize; }
        r::Color Fade(r::Color color, float) { return color; }
        r::Color yellowColor() { return {}; }
        enum { BACKGROUND_COLOR, BUTTON };
        r::Color getGuiColor(int) { return {}; }
        float getGuiButtonBorderWidth() { return 2.f; }
        void beginClip(float, float, float, float) {}
        void EndScissorMode() {}
        namespace smooth {
            inline float Feather = 1.f;
            void fillRoundedRectangle(r::Rectangle box, float, r::Color) { fills.push_back(box); }
            float cornerRadius(r::Rectangle, float) { return 0.f; }
            std::vector<r::Vector2> roundedRectanglePoints(r::Rectangle, float) { return {}; }
            void fillConvexPolygon(const std::vector<r::Vector2>&, r::Color) {}
        }
        struct ColoredRun { std::string text; r::Color color; };
        using ColoredLine = std::vector<ColoredRun>;
        auto wrapColoredText(const r::Font&, float, ColoredLine line, float) -> std::vector<ColoredLine> { return {line}; }
        float coloredLineWidth(const r::Font& font, float size, const ColoredLine& line) {
            float width = 0.f;
            for (const auto& run : line) width += font.MeasureText(run.text, size, FontSpacing).x;
            return width;
        }
        void drawCenteredLines(const r::Font&, float, const std::vector<ColoredLine>&, r::Rectangle, float, float, float) {}
        struct PlaySlots { r::Vector2 top, left, right, bottom; };
        """
        paint = SOURCE[SOURCE.index("struct NoticePaint {"):SOURCE.index("// The colors of the notices of the clock:")]
        helpers = "\n".join(function(name) for name in (
            "playSlots", "contractHeaderCenter", "miserCardsPanelBounds", "timeNoticeTop", "drawNoticeBox",
        ))
        turn = function("drawYourTurn")
        arrow = "r::Rectangle turnArrow(bool delegated) {\n"
        arrow += "const auto handTop = VirtualH - CardHeight - MyCardBorderMarginY;\n"
        arrow += declaration("gap", function("drawMyHand")) + "\n"
        arrow += "const auto textSize = r::Vector2{500.f, static_cast<float>(FontSizeM)};\n"
        arrow += "const auto textX = (VirtualW - textSize.x) * 0.5f;\n"
        arrow += "\n".join(declaration(name, turn) for name in ("textY", "shift", "rect"))
        arrow += "\nif (delegated) {\n" + turn[turn.index("const auto cardBottom"):turn.index("} else if (ctx().cardsOnTable")]
        arrow += "\n}\nconst auto arrowSize = static_cast<float>(FontSizeXL);\nif (delegated) {\n"
        arrow += declaration("arrowY", turn) + "\nreturn {rect.x, arrowY, arrowSize, arrowSize};\n}\n"
        down = turn[turn.index("} else if (ctx().stage == GameStage::PLAYING)"):]
        arrow += declaration("arrow", down) + "\nreturn {arrow.x, arrow.y, arrowSize * .9f, arrowSize * .9f};\n}\n"
        main = r"""
        float right(r::Rectangle box) { return box.x + box.width; }
        float bottom(r::Rectangle box) { return box.y + box.height; }
        bool overlaps(r::Rectangle a, r::Rectangle b) {
            return a.x < right(b) && right(a) > b.x && a.y < bottom(b) && bottom(a) > b.y;
        }
        float overlapHeight(r::Rectangle a, r::Rectangle b) {
            return overlaps(a, b) ? std::min(bottom(a), bottom(b)) - std::max(a.y, b.y) : 0.f;
        }
        r::Rectangle textBounds(const TextDraw& draw) {
            const auto& font = draw.font == 1 ? ctx().fontM : ctx().fontS;
            const auto extent = font.MeasureText(draw.text, draw.size, draw.spacing);
            return {draw.pos.x, draw.pos.y, extent.x, extent.y};
        }
        void printBox(r::Rectangle box) {
            std::cout << '(' << box.x << ',' << box.y << ',' << box.width << ',' << box.height << ')';
        }
        r::Rectangle paintedBounds() {
            assert(fills.size() == 3);
            auto box = fills.front();
            for (const auto& fill : fills) {
                const auto x = std::min(box.x, fill.x), y = std::min(box.y, fill.y);
                box = {x, y, std::max(right(box), right(fill)) - x, std::max(bottom(box), bottom(fill)) - y};
            }
            return {box.x - smooth::Feather, box.y - smooth::Feather,
                    box.width + smooth::Feather * 2.f, box.height + smooth::Feather * 2.f};
        }
        int main() {
            std::size_t checks = 0, rightCardOverlaps = 0, warningTextOverlaps = 0;
            const auto tenWidth = ctx().fontM.MeasureText("10", FontSizeM, FontSpacing).x;
            assert(tenWidth > 52.f && tenWidth < 54.f);
            std::cout << "hhea-normalized nominal 10 width=" << tenWidth << ", misere panel=";
            printBox(miserCardsPanelBounds());
            std::cout << "; FreeType sizing/hinting not simulated\n";
            for (float feather : {0.5f, 1.f, 2.f, 4.f, 8.f}) {
                smooth::Feather = feather;
                for (bool miser : {false, true}) {
                    for (int state = 0; state < 32; ++state) {
                        context = {};
                        context.miserCardsPanel.isVisible = miser;
                        context.bidding.isVisible = state & 1;
                        context.allPass = state & 2;
                        context.flyingTalon = state & 4;
                        context.pendingTalon = state & 8;
                        context.offerButton.isVisible = state & 16;
                        context.offerButton.isCountering = (state & 16) && (state & 1);
                        context.offerPopUp.isVisible = (state & 16) && (state & 2);
                        for (const auto& [title, text] : samples) {
                            for (int frame = 0; frame <= 40; ++frame) {
                                const auto elapsed = frame * 0.005;
                                const auto paintFor = [](const r::Rectangle&) { return NoticePaint{}; };
                                textDraws.clear(); fills.clear();
                                const auto natural = drawNoticeBox("icon", title, text, elapsed, 1.f, paintFor);
                                const auto pauseCenter = VirtualH * (context.offerButton.isVisible || context.offerButton.isCountering ? .27f : .71f);
                                const auto pauseRise = (1.f - std::min(1.f, static_cast<float>(elapsed / .2))) * FontSizeM * .3f;
                                assert(natural.y == pauseCenter - natural.height * .5f + pauseRise);
                                const auto naturalDraws = textDraws;
                                textDraws.clear(); fills.clear();
                                const auto box = drawNoticeBox("icon", title, text, elapsed, 1.f, paintFor, false, true);
                                assert(box.width == natural.width && box.height == natural.height);
                                assert(box.x == (VirtualW - box.width) * 0.5f);
                                assert(box.y == timeNoticeTop()); // no vertical entrance or state-dependent fallback
                                const auto expectedTop = miser ? bottom(miserCardsPanelBounds()) + TimeNoticeGap
                                    : contractHeaderCenter().y + FontSizeL * 0.5f + TimeNoticeGap;
                                assert(box.y == expectedTop);
                                assert(std::abs(box.height - (text.empty() ? 76.8f : 107.6f)) < 0.002f);
                                assert(textDraws.size() == naturalDraws.size());
                                for (std::size_t i = 0; i < textDraws.size(); ++i) {
                                    const auto& draw = textDraws[i]; const auto& original = naturalDraws[i];
                                    assert(draw.font == original.font && draw.text == original.text);
                                    assert(draw.size == original.size && draw.spacing == original.spacing);
                                    assert(std::abs(draw.pos.x - box.x - (original.pos.x - natural.x)) < 0.002f);
                                    assert(std::abs(draw.pos.y - box.y - (original.pos.y - natural.y)) < 0.002f);
                                }
                                assert(textDraws[0].size == FontSizeM - 1 && textDraws[1].size == FontSizeM);
                                assert(textDraws[1].text == title);
                                if (!text.empty()) assert(textDraws[2].size == FontSizeS && textDraws[2].text == text);
                                const auto painted = paintedBounds();
                                assert(bottom(painted) < turnArrow(false).y && bottom(painted) < turnArrow(true).y);
                                const auto upper = playSlots().top;
                                const auto talon = r::Rectangle{upper.x, upper.y, CardWidth, CardHeight};
                                if (miser) {
                                    const auto lower = playSlots().bottom, side = playSlots().right;
                                    const auto bottomCard = r::Rectangle{lower.x, lower.y, CardWidth, CardHeight};
                                    const auto rightCard = r::Rectangle{side.x, side.y, CardWidth, CardHeight};
                                    assert(!overlaps(painted, bottomCard)); // realistic lone-bottom scenario
                                    assert(!overlaps(textBounds(textDraws[1]), rightCard)); // all localized headings fit
                                    if (overlaps(box, rightCard)) ++rightCardOverlaps; // report, never move/resize to hide it
                                    if (!text.empty() && overlaps(textBounds(textDraws[2]), rightCard)) ++warningTextOverlaps;
                                } else {
                                    assert(!overlaps(textBounds(textDraws[1]), talon)); // all-pass bonus text also stays clear
                                }
                                if (feather == 1.f && state == (miser ? 0 : 2) && frame == 40) {
                                    const auto pos = miser ? playSlots().right : playSlots().top;
                                    const auto card = r::Rectangle{pos.x, pos.y, CardWidth, CardHeight};
                                    std::cout << (miser ? "misere lone-right: " : "all-pass landed talon: ") << title << "\n  pill=";
                                    printBox(box);
                                    std::cout << ", card="; printBox(card);
                                    std::cout << ", pill overlap height=" << overlapHeight(box, card);
                                    std::cout << ", heading bottom=" << bottom(textBounds(textDraws[1]));
                                    if (!text.empty()) {
                                        std::cout << ", warning text="; printBox(textBounds(textDraws[2]));
                                        std::cout << ", warning overlap height=" << overlapHeight(textBounds(textDraws[2]), card);
                                    }
                                    std::cout << '\n';
                                }
                                ++checks;
                            }
                        }
                    }
                }
            }
            std::cout << checks << " production-renderer cases passed; native sizes 48/26/47, center 1280, anchors fixed\n"
                << "lone-right misere body intersections observed: " << rightCardOverlaps
                << "; warning text intersections: " << warningTextOverlaps
                << "; lone-bottom intersections: 0; foreground order checked separately\n";
        }
        """
        program = "\n".join((preamble, constants, metrics, stubs, paint, helpers, arrow, main))
        with tempfile.TemporaryDirectory(prefix="time-notice-", dir="/tmp/opencode") as directory:
            source, binary = Path(directory) / "geometry.cpp", Path(directory) / "geometry"
            source.write_text(program)
            subprocess.run(["clang++", "-std=c++23", "-Wall", "-Wextra", str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
