// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "client.hpp"

#include "common/common.hpp"
#include "common/logger.hpp"
#include "common/proto.hpp"
#include "common/time.hpp"
#include "smooth_shapes.hpp"
#include "version.hpp"

#include <docopt.h>
#include <emscripten/emscripten.h>
#include <emscripten/val.h>
#include <emscripten/websocket.h>
#include <range/v3/all.hpp>
#include <raylib.h>

#include <limits>

namespace {

bool guiOwnsMouse = true;

// Raygui's lock also blocks text editing. Hide the pointer from windows that do not own it even when unlocked.
[[nodiscard]] auto guiMousePosition() -> Vector2
{
    constexpr auto outside = -std::numeric_limits<float>::infinity();
    return guiOwnsMouse ? GetMousePosition() : Vector2{outside, outside};
}

} // namespace

#define RAYGUI_TEXTSPLIT_MAX_ITEMS 128
#define RAYGUI_TEXTSPLIT_MAX_TEXT_SIZE 8192
// The bundled scroll panel still derives its minimum height from this legacy value.
#define RAYGUI_WINDOWBOX_STATUSBAR_HEIGHT 36
#define RAYGUI_IMPLEMENTATION
#define GetMousePosition guiMousePosition
// The text, raygui's and raylib-cpp's too, drawn on whole pixels of the screen (`prefDrawTextCodepoint`)
void prefDrawTextCodepoint(Font font, int codepoint, Vector2 position, float fontSize, Color tint);
void prefDrawTextEx(Font font, const char* text, Vector2 position, float fontSize, float spacing, Color tint);
#define DrawTextCodepoint(...) prefDrawTextCodepoint(__VA_ARGS__)
#define DrawTextEx(...) prefDrawTextEx(__VA_ARGS__)
#include <raygui.h>
#undef GetMousePosition
#include <raylib-cpp.hpp>
#include <spdlog/spdlog.h>
// The glyphs rasterized with hinting and between pixels (`rasterizeGlyphs`)
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_TRUETYPE_TABLES_H

#include <algorithm>
#include <cassert>
#include <cmath>
#include <concepts>
#include <cstring>
#include <deque>
#include <functional>
#include <gsl/gsl>
#include <list>
#include <mdspan>
#include <numbers>
#include <numeric>
#include <random>
#include <set>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace pref {
namespace {

namespace r = raylib;

struct Context;
[[nodiscard]] auto ctx() -> Context&;

constexpr auto PlayerIdStorageKey = "player_id";
constexpr auto PlayerNameStorageKey = "player_name";
constexpr auto AuthTokenStorageKey = "auth_token";
constexpr auto MicMutedStorageKey = "mic_muted";
constexpr auto VoiceMutedStorageKey = "voice_muted";
constexpr auto VoiceChatStorageKey = "voice_chat";
constexpr auto PracticeDecisionOddsStorageKey = "practice_decision_odds";

[[maybe_unused]] [[nodiscard]] auto operator+(const r::Vector2& lhs, const float rhs) -> r::Vector2
{ return Vector2AddValue(lhs, rhs); }

[[maybe_unused]] [[nodiscard]] auto operator-(const r::Vector2& lhs, const float rhs) -> r::Vector2
{ return Vector2SubtractValue(lhs, rhs); }

[[maybe_unused]] [[nodiscard]] constexpr auto operator+(r::Rectangle lhs, const float value) noexcept -> r::Rectangle
{
    lhs.x -= value * 0.5f;
    lhs.y -= value * 0.5f;
    lhs.width += value;
    lhs.height += value;
    return lhs;
}

[[maybe_unused]] [[nodiscard]] constexpr auto operator-(r::Rectangle lhs, const float value) noexcept -> r::Rectangle
{
    lhs.x += value * 0.5f;
    lhs.y += value * 0.5f;
    lhs.width -= value;
    lhs.height -= value;
    return lhs;
}

// Keep the outline inside the painted rectangle, so adjacent pieces keep their original spacing.
auto strokeInsetRoundedRectangle(
    const r::Rectangle& bounds, const float leftRadius, const float rightRadius, const float width, const Color tint)
    -> void
{
    if (width <= 0.f or tint.a == 0) { return; }
    const auto path
        = smooth::roundedRectanglePoints(bounds - width, leftRadius - width * 0.5f, rightRadius - width * 0.5f);
    smooth::strokeClosed(path, width, tint);
}

auto strokeInsetRoundedRectangle(const r::Rectangle& bounds, const float radius, const float width, const Color tint)
    -> void
{ strokeInsetRoundedRectangle(bounds, radius, radius, width, tint); }

enum class Shift : std::uint8_t {
    None = 1 << 0,
    Horizont = 1 << 1,
    Vertical = 1 << 2,
    Positive = 1 << 3,
    Negative = 1 << 4,
};

[[nodiscard]] constexpr auto operator&(const Shift lhs, const Shift rhs) noexcept -> Shift
{ return static_cast<Shift>(std::to_underlying(lhs) & std::to_underlying(rhs)); }

[[nodiscard]] constexpr auto operator|(const Shift lhs, const Shift rhs) noexcept -> Shift
{ return static_cast<Shift>(std::to_underlying(lhs) | std::to_underlying(rhs)); }

[[nodiscard]] constexpr auto hasShift(const Shift value, const Shift flag) noexcept -> bool
{ return (value & flag) == flag; }

[[nodiscard]] constexpr auto easeOutCubic(const float t) noexcept -> float
{
    const auto clamped = std::clamp(t, 0.0f, 1.0f);
    const auto inv = 1.0f - clamped;
    return 1.0f - inv * inv * inv;
}

[[nodiscard]] constexpr auto easeInCubic(const float t) noexcept -> float
{
    const auto clamped = std::clamp(t, 0.0f, 1.0f);
    return clamped * clamped * clamped;
}

[[nodiscard]] constexpr auto easeInOutCubic(const float t) noexcept -> float
{
    const auto clamped = std::clamp(t, 0.0f, 1.0f);
    if (clamped < 0.5f) { return 4.0f * clamped * clamped * clamped; }
    const auto inv = -2.0f * clamped + 2.0f;
    return 1.0f - (inv * inv * inv) * 0.5f;
}

constexpr auto CardMotionPixelsPerSecond = 1500.0;
constexpr auto TricksTakenAnimationDurationMs = 360.0;
constexpr auto TricksTakenAnimationDelayFraction = 0.65;
constexpr auto LastTrickOrTalonFlipDurationMs = TricksTakenAnimationDurationMs;

[[nodiscard]] auto cardMotionDurationMs(const double distancePx) -> double
{ return (distancePx / CardMotionPixelsPerSecond) * 1000.0; }

[[nodiscard]] auto cardMotionDurationMs(const r::Vector2& from, const r::Vector2& to) -> double
{ return cardMotionDurationMs(static_cast<double>(Vector2Distance(from, to))); }

template<std::ranges::input_range PositionsFrom, std::ranges::input_range PositionsTo>
[[nodiscard]] auto groupedCardMotionDurationMs(const PositionsFrom& fromPositions, const PositionsTo& toPositions)
    -> double
{
    auto maxDistance = 0.0;
    for (auto&& [from, to] : rv::zip(fromPositions, toPositions)) {
        maxDistance = std::max(maxDistance, static_cast<double>(Vector2Distance(from, to)));
    }
    return cardMotionDurationMs(maxDistance);
}

template<std::ranges::input_range Positions>
[[nodiscard]] auto positionsCenter(const Positions& positions) -> r::Vector2
{
    auto sum = r::Vector2{};
    auto count = 0.0f;
    for (const auto& pos : positions) {
        sum = Vector2Add(sum, pos);
        count += 1.0f;
    }
    return count == 0.0f ? r::Vector2{} : Vector2Scale(sum, 1.0f / count);
}

[[nodiscard]] auto groupedAnchorMotionDurationMs(const auto& fromPositions, const auto& toPositions) -> double
{ return cardMotionDurationMs(positionsCenter(fromPositions), positionsCenter(toPositions)); }

template<std::ranges::forward_range Range>
[[nodiscard]] auto indexOf(const Range& values, const std::string_view target) -> int
{
    const auto it = rng::find(values, target);
    if (it == rng::end(values)) { return -1; }
    return gsl::narrow_cast<int>(rng::distance(rng::begin(values), it));
}

enum class DrawPosition { Left, Top, Right };

[[nodiscard]] constexpr auto isRight(const DrawPosition drawPosition) noexcept -> bool
{ return drawPosition == DrawPosition::Right; }

[[maybe_unused]] [[nodiscard]] constexpr auto isLeft(const DrawPosition drawPosition) noexcept -> bool
{ return drawPosition == DrawPosition::Left; }

[[nodiscard]] constexpr auto handCardGapX(const std::size_t cardCount) noexcept -> float
{
    static constexpr auto maxHandSize = 12uz;
    if (cardCount >= maxHandSize) { return CardOverlapX; }
    static constexpr auto TargetTwoCardOverlap = 0.15f; // 2 cards keeps 15% overlap
    static constexpr auto targetTwoCardVisibleWidth = (1.f - TargetTwoCardOverlap) * CardWidth;
    static constexpr auto maxHandGapX = (static_cast<float>(maxHandSize - 1) * targetTwoCardVisibleWidth - CardOverlapX)
        / static_cast<float>(maxHandSize - 2);
    if (cardCount <= 1) { return maxHandGapX; }
    const auto missingCards = static_cast<float>(maxHandSize - cardCount);
    const auto maxGapIncrease = maxHandGapX - CardOverlapX;
    return CardOverlapX + missingCards * (maxGapIncrease / static_cast<float>(maxHandSize - 1));
}

[[nodiscard]] constexpr auto handCardGapY(const std::size_t cardCount) noexcept -> float
{
    static constexpr auto maxHandSize = 10uz;
    if (cardCount >= maxHandSize) { return CardOverlapY; }
    static constexpr auto TargetTwoCardOverlap = 0.15f; // 2 cards keeps 15% overlap
    static constexpr auto targetTwoCardVisibleHeight = (1.f - TargetTwoCardOverlap) * CardHeight;
    static constexpr auto maxHandGapY
        = (static_cast<float>(maxHandSize - 1) * targetTwoCardVisibleHeight - CardOverlapY)
        / static_cast<float>(maxHandSize - 2);
    if (maxHandSize <= 1) { return maxHandGapY; }
    const auto progress = static_cast<float>(maxHandSize - cardCount) / static_cast<float>(maxHandSize - 1);
    const auto maxGapIncrease = maxHandGapY - CardOverlapY;
    return CardOverlapY + progress * progress * progress * maxGapIncrease;
}

template<typename... Args>
[[nodiscard]] auto resources(Args&&... args) -> std::string
{ return (fs::path("resources") / ... / std::forward<Args>(args)).string(); }

[[nodiscard]] auto sounds(const std::string_view name) -> std::string
{ return resources("sounds", name); }

[[nodiscard]] auto fonts(const std::string_view name) -> std::string
{ return resources("fonts", name); }

[[nodiscard]] auto shaders(const std::string_view name) -> std::string
{ return resources("shaders", name); }

[[nodiscard]] auto isAtlasDeck() noexcept -> bool;
[[nodiscard]] auto isEnglishCardLanguage() noexcept -> bool;

[[nodiscard]] constexpr auto usesAlternativeFaceOnNonEnglish(const CardNameView name) noexcept -> bool
{
    const auto rank = cardRank(name);
    return rank == PREF_JACK || rank == PREF_QUEEN || rank == PREF_ACE;
}

[[nodiscard]] auto handCardResourcePath(
    const CardNameView name, const std::string_view deck, const bool englishLanguage) -> std::string
{
    const auto languageDir = (englishLanguage || !usesAlternativeFaceOnNonEnglish(name)) ? "english" : "alternative";
    return resources("cards", deck, languageDir, fmt::format("{}.png", name));
}

[[nodiscard]] auto lastTrickCardResourcePath(const CardNameView name, const bool englishLanguage) -> std::string
{
    const auto languageDir = (englishLanguage || !usesAlternativeFaceOnNonEnglish(name)) ? "english" : "alternative";
    return resources("cards", "simple", languageDir, fmt::format("{}.png", name));
}

// The scale the cards are made in: of the window, not above 1 (the art is of the size of the virtual screen)
[[nodiscard]] auto cardScale() -> float;

// The pixels the pictures of `loadScaledTexture` are made of, by their textures (which say they are of their sizes in
// the virtual screen): what `drawScaledTexture` draws them in
[[nodiscard]] auto scaledTexturePixels() -> std::map<unsigned int, r::Vector2>&
{
    static auto pixels = std::map<unsigned int, r::Vector2>{};
    return pixels;
}

// The picture made smaller, each pixel the average of the ones it covers (weighted by their alpha, so that the
// transparent corners of a card don't darken its edge): as sharp as a smaller picture can be, without the blur of the
// softer filters of stb_image_resize, raylib's
auto shrinkByArea(r::Image& image, const int width, const int height) -> void
{
    image.Format(PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    const auto sourceW = image.width;
    const auto sourceH = image.height;
    const auto* const source = static_cast<const unsigned char*>(image.data);
    // the source pixels a pixel covers along an axis, with how much of each: from `first`, `weights`
    struct Span {
        int first{};
        int count{};
        int at{}; // of its weights in `weights`
        float sum{};
    };
    const auto spans = [](const int count, const int limit, std::vector<float>& weights) {
        const auto step = static_cast<float>(limit) / static_cast<float>(count);
        auto result = std::vector<Span>(static_cast<std::size_t>(count));
        for (auto i = 0; i < count; ++i) {
            const auto from = static_cast<float>(i) * step;
            const auto to = std::min(from + step, static_cast<float>(limit));
            auto& span = result[static_cast<std::size_t>(i)];
            span.first = static_cast<int>(from);
            span.at = static_cast<int>(std::ssize(weights));
            for (auto j = span.first; static_cast<float>(j) < to and j < limit; ++j) {
                const auto weight
                    = std::max(0.f, std::min(to, static_cast<float>(j + 1)) - std::max(from, static_cast<float>(j)));
                weights.push_back(weight);
                span.sum += weight;
                ++span.count;
            }
        }
        return result;
    };
    auto columnWeights = std::vector<float>{};
    auto rowWeights = std::vector<float>{};
    const auto columns = spans(width, sourceW, columnWeights);
    const auto rows = spans(height, sourceH, rowWeights);
    // The average is the same along one axis, then the other: the columns first, of each source row. Red, green and
    // blue by alpha, and alpha, so that the transparent corners of a card don't darken its edge.
    auto narrow = std::vector<std::array<float, 4>>(static_cast<std::size_t>(width * sourceH));
    for (auto sy = 0; sy < sourceH; ++sy) {
        const auto* const row = source + static_cast<std::ptrdiff_t>(sy) * sourceW * 4;
        for (auto x = 0; x < width; ++x) {
            const auto& span = columns[static_cast<std::size_t>(x)];
            auto sum = std::array{0.f, 0.f, 0.f, 0.f};
            for (auto k = 0; k < span.count; ++k) {
                const auto* const pixel = row + static_cast<std::ptrdiff_t>(span.first + k) * 4;
                const auto alpha = static_cast<float>(pixel[3]) * columnWeights[static_cast<std::size_t>(span.at + k)];
                sum[0] += static_cast<float>(pixel[0]) * alpha;
                sum[1] += static_cast<float>(pixel[1]) * alpha;
                sum[2] += static_cast<float>(pixel[2]) * alpha;
                sum[3] += alpha;
            }
            narrow[static_cast<std::size_t>(sy * width + x)] = sum;
        }
    }
    auto pixels = static_cast<unsigned char*>(MemAlloc(static_cast<unsigned>(width * height * 4)));
    for (auto y = 0; y < height; ++y) {
        const auto& span = rows[static_cast<std::size_t>(y)];
        for (auto x = 0; x < width; ++x) {
            auto sum = std::array{0.f, 0.f, 0.f, 0.f};
            for (auto k = 0; k < span.count; ++k) {
                const auto& part = narrow[static_cast<std::size_t>((span.first + k) * width + x)];
                const auto weight = rowWeights[static_cast<std::size_t>(span.at + k)];
                for (auto c = 0uz; c < 4; ++c) { sum[c] += part[c] * weight; }
            }
            const auto area = span.sum * columns[static_cast<std::size_t>(x)].sum;
            auto* const out = pixels + (static_cast<std::ptrdiff_t>(y) * width + x) * 4;
            for (auto c = 0uz; c < 3; ++c) {
                out[c] = sum[3] > 0.f ? static_cast<unsigned char>(std::lround(sum[c] / sum[3])) : 0;
            }
            out[3] = area > 0.f ? static_cast<unsigned char>(std::lround(sum[3] / area)) : 0;
        }
    }
    MemFree(image.data);
    image.data = pixels;
    image.width = width;
    image.height = height;
    image.mipmaps = 1;
}

// The pictures last decoded, kept to be made again at another scale without decoding them again, which would take
// most of the time of a frame of a resize: the latest, about all the cards drawn at once (each one 200x290, 230 KB)
[[nodiscard]] auto decodedImage(const std::string& path) -> const r::Image&
{
    static constexpr auto Kept = 64uz;
    static auto images = std::list<std::pair<std::string, r::Image>>{}; // the latest first
    if (const auto it = std::ranges::find(images, path, &std::pair<std::string, r::Image>::first);
        it != std::end(images)) {
        images.splice(std::begin(images), images, it);
        return images.front().second;
    }
    images.emplace_front(path, r::Image{path});
    images.front().second.Format(PIXELFORMAT_UNCOMPRESSED_R8G8B8A8); // as it is made smaller (`shrinkByArea`)
    if (std::size(images) > Kept) { images.pop_back(); }
    return images.front().second;
}

// A picture made in the pixels it is drawn in on the screen (`scale` of its size in the virtual screen), made smaller
// once rather than squeezed as it is drawn, which skips pixels. It says it is of its size in the virtual screen
// (width, height): it is drawn, measured and hit there, and raylib maps all of it onto whatever it is drawn in.
[[nodiscard]] auto loadScaledTexture(const std::string& path, const r::Vector2 size, const float scale) -> r::Texture
{
    auto image = r::Image{decodedImage(path)}; // a copy, made smaller
    const auto width = std::max(1, static_cast<int>(std::lround(size.x * scale)));
    const auto height = std::max(1, static_cast<int>(std::lround(size.y * scale)));
    if (width < image.width and height < image.height) {
        shrinkByArea(image, width, height);
    } else if (image.width != width or image.height != height) {
        image.Resize(width, height);
    }
    auto texture = image.LoadTexture();
    SetTextureFilter(texture, TEXTURE_FILTER_BILINEAR);
    scaledTexturePixels().insert_or_assign(
        texture.id, r::Vector2{static_cast<float>(texture.width), static_cast<float>(texture.height)});
    texture.width = static_cast<int>(size.x);
    texture.height = static_cast<int>(size.y);
    return texture;
}

[[nodiscard]] auto frameScale() -> float;

// The scales of the window lately, the latest first (`noteWindowScale`): what is made for them, the cards and the
// glyphs of the fonts, is kept, so that a window going back to a size it had (as a tiling window manager switches
// between a few) draws its first frame without making them again, which takes tens of milliseconds
inline constexpr auto KeptScales = 3uz;

[[nodiscard]] auto recentScales() -> std::deque<float>&
{
    static auto scales = std::deque<float>{};
    return scales;
}

[[nodiscard]] auto isRecentScale(const float scale) -> bool
{
    return std::ranges::any_of(recentScales(), [&](const float recent) { return std::abs(recent - scale) < 1e-4f; });
}

// The pictures made for the scales of the window (`loadScaledTexture`), by file and size in pixels, with the scale of
// the window they were last drawn at: those of a scale no longer recent go at the start of a frame
// (`forgetOldScaledTextures`), never during one, so a texture handed out stays good through the frame
struct ScaledTexture {
    r::Texture texture;
    float windowScale{};
};

[[nodiscard]] auto scaledTextures() -> std::map<std::tuple<std::string, int, int>, ScaledTexture>&
{
    static auto textures = std::map<std::tuple<std::string, int, int>, ScaledTexture>{};
    return textures;
}

[[nodiscard]] auto scaledTextureKey(const std::string& path, const r::Vector2 size, const float scale)
    -> std::tuple<std::string, int, int>
{
    return {
        path,
        std::max(1, static_cast<int>(std::lround(size.x * scale))),
        std::max(1, static_cast<int>(std::lround(size.y * scale)))};
}

// The picture is made for this size in the virtual screen at this scale: one that isn't is made when it is drawn, at
// once, not drawn resampled meanwhile
[[nodiscard]] auto isScaledTextureMade(const std::string& path, const r::Vector2 size, const float scale) -> bool
{ return scaledTextures().contains(scaledTextureKey(path, size, scale)); }

[[nodiscard]] auto isResizing() -> bool;

// The picture made for this size at this scale, made when it isn't. While the window is being resized (dragged,
// `isResizing`), the one made for the nearest size is drawn instead, if there is one: made for every size the window
// passes through, the frames would take tens of milliseconds each.
[[nodiscard]] auto scaledTexture(const std::string& path, const r::Vector2 size, const float scale) -> const r::Texture&
{
    auto& textures = scaledTextures();
    const auto key = scaledTextureKey(path, size, scale);
    if (isResizing() and not textures.contains(key)) {
        auto nearest = std::end(textures);
        for (auto it = textures.lower_bound({path, 0, 0}); it != std::end(textures) and std::get<0>(it->first) == path;
             ++it) {
            if (nearest == std::end(textures)
                or std::abs(std::get<1>(it->first) - std::get<1>(key))
                    < std::abs(std::get<1>(nearest->first) - std::get<1>(key))) {
                nearest = it;
            }
        }
        if (nearest != std::end(textures)) { return nearest->second.texture; }
    }
    auto [it, isNew] = textures.try_emplace(key);
    if (isNew) { it->second.texture = loadScaledTexture(path, size, scale); }
    it->second.windowScale = frameScale();
    return it->second.texture;
}

auto forgetOldScaledTextures() -> void
{
    std::erase_if(scaledTextures(), [](const auto& entry) {
        const auto& [key, made] = entry;
        if (isRecentScale(made.windowScale)) { return false; }
        scaledTexturePixels().erase(made.texture.id);
        return true;
    });
}

// A picture of `loadScaledTexture`, drawn in the rectangle of the virtual screen. At the size it was made for, it is
// drawn on whole pixels of the frame, a pixel of it to a pixel of the screen: copied, not resampled, sharp. Otherwise
// (squeezed as a card turns over, or larger than it was made) it is filtered.
auto drawScaledTexture(const r::Texture& texture, const r::Rectangle& dest, const Color tint = WHITE) -> void
{
    auto shown = ::Rectangle{dest};
    const auto scale = frameScale();
    if (const auto it = scaledTexturePixels().find(texture.id); it != std::end(scaledTexturePixels())) {
        const auto pixels = it->second;
        if (std::abs(dest.width * scale - pixels.x) < 1.f and std::abs(dest.height * scale - pixels.y) < 1.f) {
            shown = ::Rectangle{
                std::round(dest.x * scale) / scale,
                std::round(dest.y * scale) / scale,
                pixels.x / scale,
                pixels.y / scale};
        }
    }
    const auto source = r::Rectangle{0.f, 0.f, static_cast<float>(texture.width), static_cast<float>(texture.height)};
    DrawTexturePro(texture, source, shown, {0.f, 0.f}, 0.f, tint);
}

// A face of a card at its place, at its size
auto drawFace(const r::Texture& texture, const r::Vector2 position, const Color tint = WHITE) -> void
{
    drawScaledTexture(
        texture, {position.x, position.y, static_cast<float>(texture.width), static_cast<float>(texture.height)}, tint);
}

struct SmallCard;
[[nodiscard]] auto getSmallCard(CardNameView name) -> const SmallCard&;
auto cardPackReady(bool atlas) -> bool&;

struct Card {
    Card(CardNameView n)
        : name{n}
    {
    }

    [[nodiscard]] auto faceTexture() const -> const r::Texture&
    { return scaledTexture(facePath(), {CardWidth, CardHeight}, cardScale()); }
    [[nodiscard]] auto isCurrent() const -> bool
    { return isScaledTextureMade(facePath(), {CardWidth, CardHeight}, cardScale()); }
    [[nodiscard]] auto facePath() const -> std::string; // of the deck and the language selected

    CardNameView name;
};

// A card of the last trick or the talon, drawn smaller than a card (`LastTrickOrTalonCardH`): made in the pixels of
// that size on the screen
struct SmallCard {
    SmallCard(CardNameView n)
        : name{n}
    {
    }

    static constexpr auto DrawnScale = 1.f / 2.5f; // as large as LastTrickOrTalonCardH is of CardHeight

    [[nodiscard]] static auto scale() -> float
    { return std::min(cardScale() * DrawnScale, 1.f); }
    [[nodiscard]] auto faceTexture() const -> const r::Texture&
    { return scaledTexture(facePath(), {CardWidth, CardHeight}, scale()); }
    [[nodiscard]] auto isCurrent() const -> bool
    { return isScaledTextureMade(facePath(), {CardWidth, CardHeight}, scale()); }
    [[nodiscard]] auto facePath() const -> std::string
    { return lastTrickCardResourcePath(name, isEnglishCardLanguage()); }

    CardNameView name;
};

auto cardPackReady(const bool atlas) -> bool&
{
    static bool atlasReady = false;
    static bool pokerReady = false;
    return atlas ? atlasReady : pokerReady;
}

auto Card::facePath() const -> std::string
{
    const auto atlas = isAtlasDeck();
    assert(cardPackReady(atlas));
    const auto english = isEnglishCardLanguage() or not usesAlternativeFaceOnNonEnglish(name);
    return handCardResourcePath(name, atlas ? "atlas" : "poker", english);
}

struct CardShineShader {
    ::Shader shader{};
    int timeLoc = -1;
    int cardSizeLoc = -1;
    bool isLoaded = false;
    const Card* hoveredCard = nullptr;
    double hoverStartTime = 0.0;
};

[[nodiscard]] auto suitValue(const std::string_view suit) -> int
{
    static const auto map
        = std::map<std::string_view, int>{{PREF_SPADES, 1}, {PREF_DIAMONDS, 2}, {PREF_CLUBS, 3}, {PREF_HEARTS, 4}};
    return map.at(suit);
}

template<typename Projection = std::identity>
[[nodiscard]] auto cardLess(Projection&& proj = {})
{
    return [proj = std::forward<Projection>(proj)](auto&& lhs, auto&& rhs) {
        const auto lhsSuit = suitValue(cardSuit(std::invoke(proj, lhs)));
        const auto rhsSuit = suitValue(cardSuit(std::invoke(proj, rhs)));
        const auto lhsRank = rankValue(cardRank(std::invoke(proj, lhs)));
        const auto rhsRank = rankValue(cardRank(std::invoke(proj, rhs)));
        return std::tie(lhsSuit, lhsRank) < std::tie(rhsSuit, rhsRank);
    };
}

[[nodiscard]] auto areAllUnique(const auto& r) -> bool
{ return std::ssize(r | rng::to<std::set<std::string_view>>()) == rng::distance(r); }

struct TricksTakenAnimation {
    enum class Axis {
        Vertical,
    };

    int from{};
    int to{};
    double startedAt{};
    double durationMs{};
    Axis axis = Axis::Vertical;
};

struct LastTrickOrTalonTransition {
    std::vector<CardNameView> from;
    std::vector<CardNameView> to;
    double startedAt{};
    double durationMs{};
};

struct SeatDecision {
    enum class Kind { Bid, Whist };
    static constexpr auto duration = 0.9;
    Kind kind;
    std::string choice;
    double startedAt;
    std::uint64_t id;
};

struct Player {
    Player() = default;
    Player(PlayerId i, PlayerName n)
        : id{std::move(i)}
        , name{std::move(n)}
    {
    }

    auto sortCards() -> void
    {
        assert(areAllUnique(hand | rv::transform(&Card::name)));
        hand.sort(cardLess(&Card::name));
    }

    auto clear() -> void
    {
        hand.clear();
        whistingChoice.clear();
        howToPlayChoice.clear();
        bid.clear();
        seatDecisions.clear();
        tricksTakenAnimation.reset();
        tricksTaken = 0;
        playsOnBehalfOf.clear();
        offer = Offer::NO_OFFER;
        offerTricks = 0;
    }

    PlayerId id;
    PlayerName name;
    std::list<const Card*> hand;
    std::string bid;
    std::string whistingChoice;
    std::string howToPlayChoice;
    std::deque<SeatDecision> seatDecisions;
    PlayerId playsOnBehalfOf;
    std::optional<TricksTakenAnimation> tricksTakenAnimation;
    int tricksTaken{};
    int totalMmr{}; // of the current season
    SeasonAwards awards; // of the finished seasons
    bool isBot{};
    bool subscription{}; // talks to the other players who have one (voice chat); not shown
    bool disconnected{}; // temporarily gone, but still seated
    std::optional<double> reconnectDeadline; // in the local clock used by the reconnect countdown
    AvatarVersion avatarVersion{}; // of the picture of the player, 0 without one
    ReadyCheckState readyCheckState = ReadyCheckState::NOT_REQUESTED;
    Offer offer = Offer::NO_OFFER;
    int offerTricks{};
};

struct BiddingMenu {
    bool isVisible{};
    std::string bid;
    PlayerId playerId;
    int passRound{};
    std::size_t rank = AllRanks;

    auto clear() -> void
    {
        isVisible = false;
        bid.clear();
        playerId.clear();
        passRound = 0;
        rank = AllRanks;
    }
};

struct WhistingMenu {
    bool isVisible{};
    bool canHalfWhist{};
    std::string choice;

    auto clear() -> void
    {
        isVisible = false;
        canHalfWhist = false;
        choice.clear();
    }
};

struct HowToPlayMenu {
    bool isVisible{};
    std::string choice;

    auto clear() -> void
    {
        isVisible = false;
        choice.clear();
    }
};

[[nodiscard]] constexpr auto bidRank(const std::string_view bid) noexcept -> std::size_t
{
    for (auto i = 0uz; i < std::size(BidsRank); ++i) {
        if (BidsRank[i] == bid) { return i; }
    }
    return AllRanks;
}

[[nodiscard]] constexpr auto isRedSuit(const std::string_view suit) noexcept -> bool
{ return suit.ends_with(PREF_DIAMOND) or suit.ends_with(PREF_HEART); }

auto drawRankAndSuitText(
    const std::string_view text,
    const r::Font& font,
    const float fontSize,
    const r::Vector2& pos,
    const r::Color rankColor,
    const r::Color suitColor) -> void;

[[nodiscard]] auto getStyle(const int control, const int property) noexcept -> float
{ return static_cast<float>(GuiGetStyle(control, property)); }

[[nodiscard]] auto getGuiColor(const int control, const int property) -> r::Color
{ return {gsl::narrow_cast<unsigned int>(GuiGetStyle(control, property))}; }

[[nodiscard]] auto getGuiColor(const int property) -> r::Color
{ return getGuiColor(DEFAULT, property); }

// The relative luminance of a color and the contrast of two (as WCAG defines them)
[[nodiscard]] auto luminance(const Color color) -> float
{
    const auto linear = [](const unsigned char channel) {
        const auto value = static_cast<float>(channel) / 255.f;
        return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * linear(color.r) + 0.7152f * linear(color.g) + 0.0722f * linear(color.b);
}

[[nodiscard]] auto contrast(const float a, const float b) -> float
{ return (std::max(a, b) + 0.05f) / (std::min(a, b) + 0.05f); }

[[nodiscard]] auto readableTextToward(
    const Color preferred, const Color fallback, const float background, const float minContrast = 4.5f) -> Color
{
    static constexpr auto steps = 10;
    for (auto step = 0; step < steps; ++step) {
        const auto color = ColorLerp(preferred, fallback, static_cast<float>(step) / static_cast<float>(steps));
        if (contrast(luminance(color), background) >= minContrast) { return color; }
    }
    return fallback;
}

[[nodiscard]] auto contrastingInk(const Color preferred, const Color fill, const float minContrast = 4.5f) -> r::Color
{
    const auto background = luminance(fill);
    const auto fallback = contrast(1.f, background) > contrast(0.f, background) ? WHITE : BLACK;
    return readableTextToward(preferred, fallback, background, minContrast);
}

// Text that is meant to be dim but read (the agreements, notes, hints, friends who are away): blend the disabled
// text color of the scheme toward its normal one until it stands out from the background.
[[nodiscard]] auto mutedTextColor(const int control, const r::Color under = getGuiColor(BACKGROUND_COLOR)) -> r::Color
{
    return readableTextToward(
        getGuiColor(control, TEXT_COLOR_DISABLED), getGuiColor(control, TEXT_COLOR_NORMAL), luminance(under));
}

// A field may have a bright editing fill even in a dark scheme. Keep the theme's ink when it reads on the actual
// fill, otherwise move it toward whichever of black or white has more contrast. Hints use solid, muted ink.
[[nodiscard]] auto fieldTextColor(const Color preferred, const Color under) -> Color
{
    auto ink = contrastingInk(preferred, under);
    ink.a = 255;
    return ink;
}

[[nodiscard]] auto fieldHintColor(const Color ink, const Color under) -> Color
{
    auto hint = readableTextToward(getGuiColor(TEXTBOX, TEXT_COLOR_DISABLED), ink, luminance(under));
    hint.a = 255;
    return hint;
}

[[nodiscard]] auto getGuiButtonBorderWidth() noexcept -> float
{ return getStyle(BUTTON, BORDER_WIDTH); }

[[nodiscard]] auto getGuiTextSize() noexcept -> float
{ return getStyle(DEFAULT, TEXT_SIZE); }

[[nodiscard]] auto measureGuiText(const std::string& text) -> r::Vector2
{ return MeasureTextEx(GuiGetFont(), text.c_str(), getGuiTextSize(), FontSpacing); }

template<
    std::invocable Get,
    typename Value = std::invoke_result_t<Get>,
    std::invocable<Value> Set,
    std::invocable ModifyAndDraw>
auto withTemporary(Get&& get, Set&& set, ModifyAndDraw&& modifyAndDraw)
{
    const Value prev = get();
    const auto _ = gsl::finally([&] {
        if (get() != prev) { std::forward<Set>(set)(prev); };
    });
    return std::forward<ModifyAndDraw>(modifyAndDraw)();
}

template<std::invocable Draw>
auto withGuiStyle(const int control, const int property, const int newValue, Draw&& draw)
{
    return withTemporary(
        [&] { return GuiGetStyle(control, property); },
        [&](const int prevValue) { GuiSetStyle(control, property, prevValue); },
        [&] {
            GuiSetStyle(control, property, newValue);
            return std::forward<Draw>(draw)();
        });
}

template<std::invocable Draw>
[[maybe_unused]] auto withGuiStyles(
    const int control, const std::initializer_list<std::pair<int, int>> propertiesAndNewValues, Draw&& draw)
{
    const auto propertiesAndPrevValues = propertiesAndNewValues
        | rv::transform(unpair([&](const int property, const int newValue) {
                                             const auto prevValue = GuiGetStyle(control, property);
                                             GuiSetStyle(control, property, newValue);
                                             return std::pair{property, prevValue};
                                         }))
        | rng::to_vector;
    const auto _ = gsl::finally([&] {
        for (auto [property, prevValue] : propertiesAndPrevValues) { GuiSetStyle(control, property, prevValue); }
    });
    return std::forward<Draw>(draw)();
}

template<std::invocable Draw>
auto withGuiStyle(const int control, const int prevProperty, const int newProperty, const bool condition, Draw&& draw)
{
    return withTemporary(
        [&] { return GuiGetStyle(control, prevProperty); },
        [&](const int prevValue) { GuiSetStyle(control, prevProperty, prevValue); },
        [&] {
            if (condition) { GuiSetStyle(control, prevProperty, GuiGetStyle(control, newProperty)); }
            return std::forward<Draw>(draw)();
        });
}

template<std::invocable Draw>
auto withGuiState(const int newState, const bool condition, Draw&& draw)
{
    return withTemporary(
        [] { return GuiGetState(); },
        [](const auto prevState) { GuiSetState(prevState); },
        [&] {
            if (condition) { GuiSetState(newState); }
            return std::forward<Draw>(draw)();
        });
}

[[nodiscard]] constexpr auto localizeText(const GameText text, const GameLang lang) noexcept -> std::string_view
{
    static constexpr auto langs = std::array{&Localication::en, &Localication::ua, &Localication::ru};
    return localization[std::to_underlying(text)].*langs[std::to_underlying(lang)];
}

[[nodiscard]] constexpr auto whistingChoiceToGameText(const std::string_view choice) noexcept -> GameText
{
    using enum GameText;
    if (choice == localizeText(Whist, GameLang::English)) { return Whist; }
    if (choice == localizeText(HalfWhist, GameLang::English)) { return HalfWhist; }
    if (choice == localizeText(Catch, GameLang::English)) { return Catch; }
    if (choice == localizeText(Check, GameLang::English)) { return Check; }
    if (choice == localizeText(Trust, GameLang::English)) { return Trust; }
    if (choice == localizeText(Pass, GameLang::English)) { return Pass; }
    return None;
}

// The size of a font in pixels of the virtual screen, which it is drawn and measured at: its glyphs may be rasterized
// at another (`withRaster`)
[[nodiscard]] auto fontSize(const ::Font& font) noexcept -> float
{ return static_cast<float>(font.baseSize); }

// The one scale of sizes of the windows and their controls, and the lines the windows are placed on. A window takes
// its controls' heights, its paddings and its width from here rather than its own numbers, so that a field, a button or
// a row is as tall in one window as in another.
namespace layout {

// Heights
inline constexpr auto PrimaryH
    = 120.f; // a decision: the main action of a screen (FIND MATCH), whist or pass, an answer
inline constexpr auto ControlH = 56.f; // a text field, a text button, a choice, a switch, a row with an avatar
inline constexpr auto CompactH = 44.f; // a square icon button in a row
inline constexpr auto ListRowH = 40.f; // a row of a list of texts or of a table (phrases, schemes, scoreboard, ladder)
inline constexpr auto ListRowGap = 4.f; // between the rows of a list
inline constexpr auto SliderRowH = 78.f; // a slider with its label above it (the voice volume)
inline constexpr auto HintH = 60.f; // the lines under the fields of a form: what is wrong, what to do next
inline constexpr auto HeaderH = 74.f; // the title bar of a window
inline constexpr auto PanelHeadingH = 44.f; // the heading of a panel in a window

// Spacing
inline constexpr auto Pad = 20.f; // from the edge of a window to its content
inline constexpr auto Gap = 12.f; // between two controls, two panels, two windows
inline constexpr auto IconGap = 6.f; // between a field and the eye beside it
inline constexpr auto LineGap = 8.f; // between two lines of text
inline constexpr auto PanelPad = 12.f; // from the edge of a panel in a window to its content

// Widths of the windows
// a form or a question (login, sign-up, confirmations), and the windows and panels of the columns at the sides
// (settings, profile, phrases, voice volume, ladder, friends)
inline constexpr auto DialogW = 552.f;
inline constexpr auto WideW = 870.f; // a window with more to tell (announcements)
inline constexpr auto ButtonW = 280.f; // a button that isn't as wide as its window (the terms, an announcement)

// Where the windows are placed: in columns at the left and the right, in line with the ends of the toolbars (`Margin`
// from the edges of the screen); under the toolbar at the top (`TopY`) and above the one at the bottom (`BottomY`)
inline constexpr auto Margin = BorderMargin;
inline constexpr auto LeftX = Margin;
inline constexpr auto RightX = VirtualW - Margin;
inline constexpr auto TopY = BorderMargin + ToolbarButtonSize + Gap;
inline constexpr auto BottomY = VirtualH - BorderMargin - ToolbarButtonSize - Gap;
// Half of a column between the toolbars, for one of two windows that are open at once, one under the other with `Gap`
// at least between them (the ladder and the phrases)
inline constexpr auto RightHalfH = (BottomY - TopY - Gap) * 0.5f;

// A window at the left or the right column, its top under the toolbar at the top
[[nodiscard]] constexpr auto leftColumn() noexcept -> r::Vector2
{ return {LeftX, TopY}; }

[[nodiscard]] constexpr auto rightColumn(const float width) noexcept -> r::Vector2
{ return {RightX - width, TopY}; }

// A window in the middle of the screen, across and between the toolbars
[[nodiscard]] constexpr auto centered(const float width, const float height) noexcept -> r::Vector2
{ return {(VirtualW - width) * 0.5f, TopY + std::max(0.f, (BottomY - TopY - height) * 0.5f)}; }

// The middle of a pop-up of the lobby, between the title and the players
inline constexpr auto LobbyPopUpY = VirtualH * 0.23f;

// A question at the table: where the decisions of the table are (the bids), above what tells whose turn it is and the
// hand, whose chosen cards are raised
[[nodiscard]] constexpr auto tableQuestion(const float width, const float height) noexcept -> r::Vector2
{ return {(VirtualW - width) * 0.5f, std::max(TopY, BidOriginY + (BidMenuH - height) * 0.5f)}; }

} // namespace layout

// The text in capitals, as the labels of the decisions are shown: the letters of English, Ukrainian and Russian (and
// the accented Latin ones, as in Misère); anything else as it is
[[nodiscard]] auto upperText(const std::string_view text) -> std::string
{
    auto out = std::string{text};
    for (auto i = 0uz; i < std::size(out); ++i) {
        auto& c = reinterpret_cast<unsigned char&>(out[i]);
        if (c >= 'a' and c <= 'z') {
            c -= 'a' - 'A';
            continue;
        }
        if (i + 1 >= std::size(out)) { break; }
        auto& next = reinterpret_cast<unsigned char&>(out[i + 1]);
        if (c == 0xC3 and next >= 0xA0 and next <= 0xBE and next != 0xB7) { // à-þ, without ÷
            next -= 0x20;
        } else if (c == 0xD0 and next >= 0xB0 and next <= 0xBF) { // а-п
            next -= 0x20;
        } else if (c == 0xD1 and next >= 0x80 and next <= 0x8F) { // р-я
            c = 0xD0;
            next += 0x20;
        } else if (c == 0xD1 and next >= 0x90 and next <= 0x9F) { // ѐ-џ: ё, є, і, ї
            c = 0xD0;
            next -= 0x10;
        } else if (c == 0xD2 and next == 0x91) { // ґ
            next = 0x90;
        }
        if (c >= 0xC0) { ++i; } // the second byte is done
    }
    return out;
}

struct SettingsMenu {
    static constexpr auto windowBoxW = layout::DialogW;
    int colorSchemeIdScroll = -1;
    int colorSchemeIdSelect = -1;
    int deckIdSelect = -1;
    int langIdSelect = -1;
    bool isVisible{};
    std::string loadedColorScheme;
    std::string loadedDeck = "atlas";
    std::string loadedLang;
    bool showPingAndFps{};
    bool showTimeOfDay = true;
    bool music = true;
    bool soundEffects = true;
    bool voiceChat = false;
    r::Vector2 grabOffset{};
    bool moving{};
    r::Vector2 windowBoxPos = layout::rightColumn(windowBoxW);
    r::Rectangle windowBox{};
};

struct ScoreSheetMenu {
    ScoreSheet score;
    ScoreSheet lastDealScore;
    FinalResult lastDealResult;
    bool isVisible{};

    auto clear() -> void
    {
        score.clear();
        lastDealScore.clear();
        lastDealResult.clear();
    }
};

namespace phrases_layout {
// the list of the phrases, with its border, as many as are shown
[[nodiscard]] constexpr auto listH(const float phrases, const float border) noexcept -> float
{ return phrases * (layout::ListRowH + layout::ListRowGap) + border * 4.f; }

// the window of the phrases: the text typed, the list (in one panel), SEND under them
[[nodiscard]] constexpr auto windowBoxH(const float listH) noexcept -> float
{
    using namespace layout;
    return HeaderH + Pad + PanelPad + ControlH + Gap + listH + PanelPad + Gap + ControlH + Pad;
}
} // namespace phrases_layout

struct PhrasesMenu {
    static constexpr auto windowBoxW = layout::DialogW;
    static constexpr auto ListViewW = windowBoxW - (layout::Pad + layout::PanelPad) * 2.f;
    static constexpr auto MaxMessageLength = 31uz; // bytes of UTF-8
    static constexpr auto SendCooldownInSec = 10;
    bool isVisible{};
    bool isSendButtonActive = true;
    int cooldown = SendCooldownInSec;
    std::map<PlayerId, std::string> text;
    r::Vector2 grabOffset{};
    bool moving{};
    static constexpr auto DefaultBorder = 2.f; // `BORDER_WIDTH` of the default style
    // As many phrases as fit in half the right column (the rest scroll): the window, above the toolbar at the bottom,
    // and the ladder, under the toolbar at the top, are as tall at most and both fit in the column. The list shows
    // whole rows only, so what is left of the half goes into the space between the two windows.
    static constexpr auto VisiblePhrases = static_cast<float>(static_cast<int>(
        (layout::RightHalfH - phrases_layout::windowBoxH(0.f) - DefaultBorder * 4.f)
        / (layout::ListRowH + layout::ListRowGap)));
    static constexpr auto MaxWindowBoxH
        = phrases_layout::windowBoxH(phrases_layout::listH(VisiblePhrases, DefaultBorder));
    // in the right column, above the toolbar at the bottom: under the settings, which are at the top of it
    r::Vector2 windowBoxPos{layout::RightX - windowBoxW, layout::BottomY - MaxWindowBoxH};
    r::Rectangle windowBox{};
};

struct Scoreboard {
    static constexpr auto ToolbarIndex = 3;
    using Table = std::vector<std::vector<std::string>>;
    float windowBoxW{};
    bool isVisible{};
    r::Vector2 grabOffset{};
    bool moving{};
    r::Vector2 windowBoxPos{};
    UserGames userGames;
    Table table;
    r::Rectangle windowBox{};
};

struct LadderMenu {
    static constexpr auto ToolbarIndex = 2;
    // as tall as the phrases at most, so that both fit in the right column at once
    static constexpr auto MaxWindowBoxH = PhrasesMenu::MaxWindowBoxH;
    float windowBoxW{};
    bool isVisible{};
    // The standings of everyone in the current season, asked for when the window opens and after every deal while it
    // is open. Without them (yet), the window ranks the players at the table.
    std::optional<LadderStandings> standings;
    r::Vector2 scroll{};
    r::Rectangle scrollView{};
    r::Vector2 grabOffset{};
    bool moving{};
    bool hasBeenGrabbed{};
    r::Vector2 windowBoxPos{};
    r::Rectangle windowBox{};

    [[nodiscard]] auto placeWindowBox(float width, float height) -> r::Rectangle;
};

struct MovingCard {
    PlayerId playerId;
    const Card* card{};
    r::Vector2 from{};
    r::Vector2 to{};
    double startedAt{};
    double durationMs{};
    bool revealFromBack = false;
    bool playSoundOnArrival = false;
};

struct TalonTransferCard {
    const Card* card{};
    r::Vector2 from{};
    r::Vector2 to{};
    r::Vector2 groupFromCenter{};
    r::Vector2 groupToCenter{};
    double startedAt{};
    double durationMs{};
    bool flipToBack = false;
};

struct TalonDiscardCard {
    const Card* card{};
    r::Vector2 from{};
    r::Vector2 to{};
    r::Vector2 groupFromCenter{};
    r::Vector2 groupToCenter{};
    double startedAt{};
    double durationMs{};
    bool flipToBack = false;
    bool drawBackOnly = false;
};

struct TrickCollectionCard {
    const Card* card{};
    r::Vector2 from{};
    r::Vector2 to{};
    r::Vector2 groupFromCenter{};
    r::Vector2 groupToCenter{};
    double startedAt{};
    double durationMs{};
};

struct HandRevealAnimation {
    double startedAt{};
    double durationMs{};
};

struct HandReflowAnimation {
    std::map<CardNameView, std::pair<r::Vector2, r::Vector2>> positions;
    double startedAt{};
    double durationMs{};
    int currentCardCount{};
    int futureCardCount{};
};

struct HiddenHandReflowAnimation {
    std::vector<std::pair<r::Vector2, r::Vector2>> positions;
    double startedAt{};
    double durationMs{};
    int currentCardCount{};
    int futureCardCount{};
};

struct MyHandDiscardAnimation {
    std::vector<CardNameView> drawOrder;
    std::map<CardNameView, std::pair<r::Vector2, r::Vector2>> remainingPositions;
    double startedAt{};
    double durationMs{};
    int currentCardCount{};
    int futureCardCount{};
};

struct HandLayoutMetrics {
    r::Vector2 firstLeftTopPos;
    float totalSpan{};
};

struct InitialDealCardAnimation {
    const Card* card{};
    r::Vector2 from{};
    r::Vector2 to{};
    double delayMs{};
    double durationMs{};
    bool drawBackOnly{};
};

struct InitialDealAnimation {
    std::vector<InitialDealCardAnimation> cards;
    double startedAt{};
};

enum class WindowId : std::uint8_t;
struct TextField;

// A key that the player has pressed, as the browser has told it (`onKeyDown`, `onKeyPress`), in the order it came:
// every repeat of a held key is one more, as the system makes them. The text fields take them (`editTextField`).
struct KeyInput {
    enum class Kind : std::uint8_t {
        Character, // `codepoint`
        Backspace,
        Delete,
        Left,
        Right,
        Home,
        End,
        SelectAll,
        Cut, // the clipboard has taken the selection
        Replace, // full-state update from native browser text input (`text`, `selStart`, `selEnd`)
        // the keys of the form, which a field doesn't take: the next field, the previous one, send it
        Tab,
        ShiftTab,
        Up,
        Down,
        Enter,
    };
    // how far a key that erases or moves the cursor goes: a character, a word (with Ctrl, or Alt on a Mac), to the
    // start or the end (with Cmd on a Mac)
    enum class Span : std::uint8_t {
        Character,
        Word,
        Line,
    };

    Kind kind{};
    char32_t codepoint{};
    Span span = Span::Character;
    bool extend{}; // Shift held while moving the cursor
    const TextField* target{}; // a cut, paste, or mobile edit belongs to the field that had the keys when it came
    std::string text{};
    std::size_t selStart{};
    std::size_t selEnd{};
    bool isComposing{};
};

enum class TextFieldKind : std::uint8_t {
    Text,
    Identifier,
    Password,
};

enum class EnterKeyKind : std::uint8_t {
    Done,
    Go,
    Next,
    Search,
    Send,
};

struct TextFieldMeta {
    WindowId window{};
    TextFieldKind kind = TextFieldKind::Text;
    EnterKeyKind enterKey = EnterKeyKind::Done;
    std::size_t maxLength{};
    bool isEditable = true;
};

[[nodiscard]] constexpr auto isFormKey(const KeyInput::Kind kind) noexcept -> bool
{ return kind >= KeyInput::Kind::Tab; }

// The selection runs from the anchor to the cursor, in either direction. Moving the cursor without Shift leaves
// the two together, with nothing selected.
struct TextField {
    std::string text;
    std::size_t cursor{}; // in bytes, at the start of a character (UTF-8)
    std::size_t anchor{}; // likewise
    // the first character in sight (a character, not a byte), when the text is wider than the field
    std::size_t scroll{};
    double typedAt{}; // the cursor doesn't blink while the player types

    auto moveCursor(const std::size_t to, const bool extend = false) -> void
    {
        cursor = to;
        if (not extend) { anchor = to; }
    }

    // the cursor at the end
    auto set(const std::string_view value) -> void
    {
        wipe();
        text = value;
        moveCursor(std::size(text));
    }

    // a password isn't left in the memory
    auto wipe() -> void
    {
        std::ranges::fill(text, '\0');
        text.clear();
        moveCursor(0);
        scroll = 0;
    }
};

// The keys pressed since the last frame, for the text field that has the focus
struct KeyInputs {
    static constexpr auto MaxSize = 256uz; // nobody types more in a frame: a bound when nobody takes them

    std::deque<KeyInput> queue;
    // a field has stopped at a key of its form (`isFormKey`) in this frame: the keys after it are for the next one,
    // when the form has acted on it (another field may have the focus then)
    bool isKept{};
    const TextField* focused{}; // the field that has taken the keys in this frame
    const TextField* wasFocused{}; // in the last frame
    bool isFocusedHidden{}; // the field that has taken the keys is a password
    bool wasFocusedHidden{};
    // The field's character rule for keys still queued when the browser asks for the selection (`selectedText`).
    // Empty when the field is a password or has handed the keys back to its form.
    std::function<bool(std::string_view, std::string_view, char32_t)> copyRule;

    struct DrawnField {
        TextFieldMeta meta;
        r::Rectangle rect{};
        TextField* field{};
    };
    struct KeepKeyboardRect {
        WindowId window{};
        r::Rectangle rect{};
    };
    struct PendingTouch {
        const TextField* field{};
        r::Vector2 virtualPos{};
    };
    std::vector<DrawnField> drawnFields;
    std::vector<KeepKeyboardRect> keepKeyboardRects;
    PendingTouch pendingTouch;
    bool isMobileInputActive{};
    const TextField* lastSyncedField{};
    std::string textAfterEdit;
};

// The terms of use and messages from the administrators share a small subset of Markdown. Keep the layout in
// virtual coordinates, not the fonts or their textures, which can change on a resize.
struct MarkdownSpan {
    std::string text;
    float x{}; // from the start of the line
    float width{};
    std::string url; // empty for ordinary text
};

struct MarkdownLine {
    enum class Kind : std::uint8_t {
        Title,
        Note,
        Heading,
        Text,
        Item,
    };

    std::vector<MarkdownSpan> spans;
    Kind kind = Kind::Text;
    r::Vector2 pos; // indent and distance from the top of the text
    float width{}; // including the indent
    bool isItemStart{}; // only the first line of a list item has a bullet
};

struct MarkdownLayout {
    std::vector<MarkdownLine> lines;
    float height{};
};

struct MarkdownView {
    enum class Drag : std::uint8_t {
        None,
        Text, // the text itself, as on a touch screen
        Thumb, // the thumb of the scroll bar
    };

    float scroll{}; // how far the text is scrolled down from its top
    bool isRead{}; // scrolled to the end once: the terms can be accepted
    Drag drag = Drag::None;
    float grabY{}; // where the text or the thumb is held: the mouse moves it from there
    r::Vector2 pressPos; // where the text was pressed: released close to it, that is a click (on a link maybe)
};

// The server has asked a user who hasn't accepted the terms of use to accept them before they are logged in, and has
// closed the connection, as after any login that didn't work out. When the player accepts them, the login, with the
// password or with the token, is asked for again on a new connection (`acceptTermsOnLogin`).
struct LoginTerms {
    bool isVisible{};
    MarkdownView window;
};

// The window where a new player signs up, in place of the login one
struct SignUp {
    enum class Field : std::uint8_t {
        Name,
        Password,
        Confirmation,
    };

    auto show() -> void
    {
        *this = {};
        isVisible = true;
        isJustShown = true;
    }

    bool isVisible{};
    bool isJustShown{}; // by the click that is still there in this frame
    bool isPending{}; // asked for, the server hasn't answered yet
    bool isPasswordShown{};
    Field activeField = Field::Name;
    TextField name;
    TextField password;
    TextField confirmation;
    GameText error = GameText::None; // what the server didn't accept
    // The terms of use come first: the player reads them to the end and accepts them, which shows the fields, or
    // declines them, which stops the sign-up
    MarkdownView terms;
    bool areTermsAccepted{};
};

// What the toolbar's last button asks: to log out in the lobby, to abandon the game during one
enum class LogoutMode { LogOut, AbandonGame };

namespace roundedWindowUi {

using layout::HeaderH;
constexpr auto MessageBoxW = layout::DialogW;
// the message, up to four lines of it with room around them, and the buttons under it
constexpr auto MessageBoxH = HeaderH + layout::Pad * 3.f + layout::ControlH + 180.f;

} // namespace roundedWindowUi

struct LogoutMessage {
    bool isVisible{};
    LogoutMode mode{}; // what it was opened for
    static constexpr auto windowBoxW = roundedWindowUi::MessageBoxW;
    r::Vector2 grabOffset{};
    bool moving{};
    r::Vector2 windowBoxPos{}; // placed when it is opened, see `dialogPos`
};

// The player deletes their account: they type their password again, the server answers with DeleteAccountResponse
struct DeleteAccountWindow {
    bool isVisible{};
    bool isPending{}; // sent, not answered yet
    TextField password;
    bool isPasswordShown{}; // the eye next to the password: the password as typed rather than stars
    GameText error = GameText::None; // what the server didn't accept
    r::Rectangle windowBox{}; // where it was drawn last
    // moved by its title bar (see `windowTable`); placed when it is first shown, then where the player leaves it
    bool isPlaced{};
    bool moving{};
    r::Vector2 grabOffset{};
    r::Vector2 windowBoxPos{};
    float windowBoxW{};

    auto show() -> void
    {
        isVisible = true;
        isPending = false;
        password.wipe();
        isPasswordShown = false;
        error = GameText::None;
    }

    auto hide() -> void
    {
        isVisible = false;
        isPending = false;
        password.wipe();
        isPasswordShown = false;
    }
};

// What a part of the window of the profile tells under its fields: what the server didn't accept, or what it did
struct ProfileNotice {
    GameText text = GameText::None;
    bool isError{};
};

// The player changes their avatar, their name or their password (from the settings). Each part is sent on its own and
// answered on its own (ChangeNameResponse, ChangePasswordResponse, SetAvatarResponse): the window tells what the
// server didn't accept, or that it is done.
struct ProfileWindow {
    enum class Field : std::uint8_t {
        NewName,
        CurrentPassword,
        NewPassword,
        Confirmation,
    };

    bool isVisible{};
    r::Rectangle box{}; // where the window is, as it was drawn last
    // moved by its title bar (see `windowTable`); placed where the settings are whenever it is shown from them, as
    // their child, then where the player leaves it
    bool isPlaced{};
    bool moving{};
    r::Vector2 grabOffset{};
    r::Vector2 windowBoxPos{};
    r::Vector2 placedPos{}; // where it was placed: moved from there, it takes the settings along when it goes back
    static constexpr auto windowBoxW = SettingsMenu::windowBoxW; // it opens in their place
    Field activeField = Field::NewName;
    TextField newName;
    TextField currentPassword;
    TextField newPassword;
    TextField confirmation;
    bool isPasswordShown{};
    bool isNamePending{}; // sent, not answered yet
    bool isPasswordPending{};
    bool isAvatarPending{}; // a picture is being chosen or sent
    // Whether the player is in the ladder of the others: what the server has said, nothing until it has (asked for
    // when the window is shown); pending while a change is sent and not answered yet
    std::optional<bool> isShownInLadder;
    bool isLadderPending{};
    std::string avatarImage; // the PNG sent: it is the player's own picture once the server takes it
    ProfileNotice avatarNotice;
    ProfileNotice nameNotice;
    ProfileNotice passwordNotice;

    auto show(const PlayerNameView name) -> void
    {
        hide();
        isVisible = true;
        isPlaced = false;
        newName.set(name);
        activeField = Field::NewName;
        avatarNotice = {};
        nameNotice = {};
        passwordNotice = {};
    }

    auto hide() -> void
    {
        isVisible = false;
        isNamePending = false;
        isPasswordPending = false;
        isAvatarPending = false;
        isLadderPending = false;
        isShownInLadder.reset();
        isPasswordShown = false;
        avatarImage.clear();
        for (auto* field : {&newName, &currentPassword, &newPassword, &confirmation}) { field->wipe(); }
    }

    [[nodiscard]] auto isPending() const noexcept -> bool
    { return isNamePending or isPasswordPending or isAvatarPending or isLadderPending; }
};

// The picture of a player as the client has it: of the version the server said, round and ready to draw
struct AvatarTexture {
    AvatarVersion version{};
    std::optional<r::Texture> texture;
};

struct MiserCardsPanel {
    bool isVisible{};
    std::vector<CardName> remaining;
    std::vector<CardName> played;

    auto clear() -> void
    {
        isVisible = false;
        remaining.clear();
        played.clear();
    }
};

struct Ping {
    static constexpr auto Interval = 15s; // 15s;
    static constexpr auto InvalidRtt = -1;
    std::unordered_map<std::int32_t, double> sentAt;
    double rtt = static_cast<double>(InvalidRtt);
};

// The cards, made when they are first asked for, each with its pictures made when they are first drawn. The map keeps
// a card where it is, so a reference to one stays good.
template<typename CardType>
struct CardTextures {
    std::map<CardNameView, CardType> cards;

    [[nodiscard]] auto get(const CardNameView name) -> const CardType&
    {
        if (const auto it = cards.find(name); it != std::end(cards)) { return it->second; }
        // The key and the card keep the name of the list, which lives as long as the program: the one asked with may
        // be a view of a message
#define PREF_X(PREF_CARD_NAME)                                                                                         \
    if (name == (PREF_CARD_NAME)) { return cards.emplace(PREF_CARD_NAME, CardType{PREF_CARD_NAME}).first->second; }
        PREF_CARDS
#undef PREF_X
        PREF_DE(name);
        std::unreachable();
    }
};

[[nodiscard]] auto cardTextures() -> CardTextures<Card>&
{
    static auto textures = CardTextures<Card>{};
    return textures;
}

[[nodiscard]] auto smallCardTextures() -> CardTextures<SmallCard>&
{
    static auto textures = CardTextures<SmallCard>{};
    return textures;
}

[[nodiscard]] auto getCard(const CardNameView name) -> const Card&
{ return cardTextures().get(name); }

auto loadCardShineShader() -> void;

[[nodiscard]] auto getSmallCard(const CardNameView name) -> const SmallCard&
{ return smallCardTextures().get(name); }

// The cards are made when they are first drawn, and again when they are drawn for another scale (`isCurrent`);
// meanwhile a card a frame is made ahead of that: the faces of the selected deck, then the small ones of the last
// trick. Again when the deck, the language or the scale changes.
auto loadNextCards() -> void
{
    if (not cardPackReady(isAtlasDeck()) or isResizing()) { return; }
    static auto selection = std::optional<std::tuple<bool, bool, float>>{};
    static auto complete = false;
    const auto current = std::tuple{isAtlasDeck(), isEnglishCardLanguage(), cardScale()};
    if (selection != current) {
        selection = current;
        complete = false;
    }
    if (complete) { return; }
#define PREF_X(PREF_CARD_NAME)                                                                                         \
    if (const auto& card = getCard(PREF_CARD_NAME); not card.isCurrent()) {                                            \
        std::ignore = card.faceTexture();                                                                              \
        return;                                                                                                        \
    }
    PREF_CARDS
#undef PREF_X
#define PREF_X(PREF_CARD_NAME)                                                                                         \
    if (const auto& card = getSmallCard(PREF_CARD_NAME); not card.isCurrent()) {                                       \
        std::ignore = card.faceTexture();                                                                              \
        return;                                                                                                        \
    }
    PREF_CARDS
#undef PREF_X
    complete = true;
}

struct PassGameTalon {
    const Card* first = nullptr;
    const Card* second = nullptr;

    auto push(const Card& card) noexcept -> void
    {
        if (first == nullptr) {
            first = &card;
        } else {
            assert(second == nullptr);
            second = &card;
        }
    }

    [[nodiscard]] auto get() noexcept -> const Card&
    {
        assert(exists());
        return *first;
    }

    [[nodiscard]] auto pop() noexcept -> const Card*
    { return std::exchange(first, std::exchange(second, nullptr)); }

    [[nodiscard]] auto exists() const noexcept -> bool
    { return first != nullptr; }

    auto clear() noexcept -> void
    {
        first = nullptr;
        second = nullptr;
    }
};

struct FriendEntry {
    PlayerId id;
    PlayerName name;
    FriendStatus status = FriendStatus::OFFLINE;
    int partySize{}; // the players of the party of the friend, the friend included: more than one when not solo
    std::uint64_t partyId{};
    AvatarVersion avatarVersion{};
    std::optional<std::int64_t> lastSeenAgo{};
    std::uint32_t partyBotCount{};
    bool isInPractice{}; // plays against bots: invited to a party, which ends that game, never asked to let in

    [[nodiscard]] auto isOnline() const noexcept -> bool
    { return status == FriendStatus::ONLINE; }
};

// A friend request that waits for an answer: who asks the player to be friends, or whom the player has asked
struct PendingFriendRequest {
    PlayerId id;
    PlayerName name;
    AvatarVersion avatarVersion{};
};

struct FriendRequestPress {
    PlayerId id;
    UserRelation relation;
    bool isArmed{};
};

// The friends of the player, whom they invite to the party or ask to be let into theirs, and the friend requests that
// wait for an answer. Kept during a game too: it tells which players at the table aren't friends yet.
struct FriendsPanel {
    static constexpr auto RefreshPeriod = 5.0; // seconds
    std::vector<FriendEntry> friends;
    std::vector<PendingFriendRequest> incoming; // who asks the player to be friends
    std::vector<PendingFriendRequest> outgoing; // whom the player has asked
    bool hasSnapshot{}; // the server has told who the friends are since the login
    std::uint64_t viewerTableId{};
    std::size_t firstRow{}; // the row the shown rows start with
    struct PartyAction {
        PartyInviteKind kind{};
        std::uint64_t joinRequestId{};

        auto operator==(const PartyAction&) const -> bool = default;
    };
    std::map<PlayerId, PartyAction> invited;

    struct ActionTween {
        float from{};
        bool to{};
        std::optional<double> startedAt;

        [[nodiscard]] auto value(const double now, const double duration) const -> float
        {
            const auto end = to ? 1.f : 0.f;
            if (not startedAt) { return end; }
            const auto t = static_cast<float>(std::clamp((now - *startedAt) / duration, 0.0, 1.0));
            return std::lerp(from, end, t * t * (3.f - 2.f * t));
        }

        auto aim(const bool target, const double now, const double duration, const float minimum = 0.f) -> void
        {
            if (to == target) { return; }
            from = std::max(minimum, value(now, duration));
            to = target;
            startedAt = now;
        }
    };
    struct ActionMotion {
        ActionTween reveal;
        ActionTween pending;
        ActionTween turn;
        bool isDrawn{};
    };
    using ActionMotions = std::map<PlayerId, ActionMotion>;
    ActionMotions inviteMotion;
    struct InvitePress {
        PlayerId id;
        PartyAction action;
        bool isCancel{};
        bool isArmed{};
    };
    std::optional<InvitePress> invitePress;
    bool pointsAtFriendAction{};

    ActionMotions removeMotion;
    struct RemovePress {
        PlayerId id;
        bool isCancel{};
        bool isArmed{};
    };
    std::optional<RemovePress> removePress;
    ActionMotions declineMotion;
    ActionMotions withdrawMotion;
    std::optional<FriendRequestPress> requestPress;
    std::optional<PlayerId> friendToRemove;
    // the confirmation of the removal, moved by its title bar (see `windowTable`); placed when it is opened
    struct RemoveConfirmation {
        static constexpr auto windowBoxW = roundedWindowUi::MessageBoxW;
        bool moving{};
        r::Vector2 grabOffset{};
        r::Vector2 windowBoxPos{};
    } removeConfirmation;
    double requestedAt = -RefreshPeriod;

    [[nodiscard]] auto requestMotions(const UserRelation relation) -> ActionMotions&
    { return relation == UserRelation::RELATION_REQUEST_SENT ? withdrawMotion : declineMotion; }

    auto clear() -> void
    {
        friends.clear();
        incoming.clear();
        outgoing.clear();
        hasSnapshot = false;
        viewerTableId = 0;
        invited.clear();
        inviteMotion.clear();
        invitePress.reset();
        pointsAtFriendAction = false;
        removeMotion.clear();
        removePress.reset();
        declineMotion.clear();
        withdrawMotion.clear();
        requestPress.reset();
        friendToRemove.reset();
        requestedAt = -RefreshPeriod;
    }
};

// A user found by a search of the window of FIND FRIENDS
struct FoundUserEntry {
    PlayerId id;
    PlayerName name;
    UserRelation relation{}; // when it was found: what the list of the friends tells counts from then on
    AvatarVersion avatarVersion{};
};

// The window where the player looks for other users, by ID, to ask them to be friends (FIND FRIENDS in
// the friends panel). The query is sent 300 ms after the last key, or at once with Enter; only the results of the
// latest one are shown, with what each user is to the player (see `relationTo`).
struct FindFriendsWindow {
    static constexpr auto SearchDelay = 0.3; // seconds after the last key
    static constexpr auto MaxRows = 1uz; // an ID finds one player; more than that are scrolled
    bool isVisible{};
    TextField query;
    double typedAt{}; // when the query changed last
    bool isQueryChanged{}; // and wasn't sent since
    std::string sentQuery; // the latest one sent, which the results are of
    std::optional<std::vector<FoundUserEntry>> results; // none until they come
    std::size_t firstRow{}; // the result the shown rows start with
    FriendsPanel::ActionMotions requestMotion;
    std::optional<FriendRequestPress> requestPress;
    r::Rectangle windowBox{}; // where it was drawn last
    // moved by its title bar (see `windowTable`); placed when it is first shown, then where the player leaves it
    bool isPlaced{};
    bool moving{};
    r::Vector2 grabOffset{};
    r::Vector2 windowBoxPos{};
    float windowBoxW{};

    auto clearRequestMotion() -> void
    {
        requestMotion.clear();
        if (requestPress) { requestPress->isArmed = false; }
    }

    auto updateResultRelation(const PlayerId& id, const UserRelation relation) -> void
    {
        if (not results) { return; }
        const auto result = rng::find(*results, id, &FoundUserEntry::id);
        if (result != results->end()) { result->relation = relation; }
    }

    auto show() -> void
    {
        hide();
        isVisible = true;
    }

    auto hide() -> void
    {
        isVisible = false;
        query = {};
        isQueryChanged = false;
        sentQuery.clear();
        results.reset();
        firstRow = 0;
        clearRequestMotion();
        requestPress.reset();
    }
};

struct PartyInvitation {
    PlayerId fromId;
    PlayerName fromName;
    PartyInviteKind kind{};
    std::uint64_t joinRequestId{};
    std::uint64_t itemId{};
};

// A localized message with a slot for a player name, rather than a name to find in the finished text
struct PlayerNoticeText {
    GameText format;
    PlayerName name;
};

using PartyNoticeText = std::variant<std::string, PlayerNoticeText>;

// A short message about the party or the match, or about the friends, shown for a while
struct PartyNotice {
    PartyNoticeText text;
    double visibleUntil{};
    GameText title = GameText::PARTY;
    std::uint64_t itemId{};

    [[nodiscard]] auto hasText() const -> bool
    {
        const auto* plain = std::get_if<std::string>(&text);
        return not plain or not plain->empty();
    }

    auto clear() -> void
    { *this = {}; }
};

// One window for the oldest invitation or a notice. Only the PARTY messages share the movable lobby position.
struct PartyPopUp {
    std::deque<PartyInvitation> invitations;
    PartyNotice notice;
    std::uint64_t latestItem{};
    std::uint64_t drawnItem{}; // which item was on screen when the next press or release came
    bool replacedDuringPress{};

    static constexpr auto windowBoxW = roundedWindowUi::MessageBoxW;
    bool isPlaced{};
    bool moving{};
    r::Vector2 grabOffset{};
    r::Vector2 windowBoxPos{};
};

struct StartGameButton {
    bool isVisible{};
};

struct ReadyCheckPopUp {
    bool isVisible{};
};

struct TalonDiscardPopUp {
    bool isVisible{};
    bool isDownThreeTricks{};
    static constexpr auto windowBoxW = roundedWindowUi::MessageBoxW;
    static constexpr auto windowBoxH = roundedWindowUi::MessageBoxH;
    r::Vector2 grabOffset{};
    bool moving{};
    r::Vector2 windowBoxPos = layout::tableQuestion(windowBoxW, windowBoxH);
};

struct OfferButton {
    bool isPossible{};
    bool isVisible{};
    bool beenClicked{};
    int selectedTricks = -1;
    int currentTricks = -1;

    auto clear() -> void
    {
        isPossible = {};
        isVisible = {};
        selectedTricks = -1;
        currentTricks = -1;
    }
};

struct OfferPopUp {
    bool isVisible{};
    PlayerId requesterId;
    bool declineForDeal{};
    double botProposalUntil{}; // practice replay: give a spectator time to read before a bot replies (ms)
};

inline constexpr auto PracticeOfferCaptionMs = 1000.0;
inline constexpr auto DealNoticeMs = 1000.0;
inline constexpr auto DealNoticeSeconds = DealNoticeMs / 1000.0;
inline constexpr auto DealScoreSheetMs = 2000.0;

struct OfferStatusMessage {
    GameText text = GameText::None;
    PlayerName name;
    double visibleUntil{};
    std::optional<std::pair<int, int>> tricks;

    auto clear() -> void
    { *this = {}; }

    auto show(
        const GameText newText,
        PlayerName playerName,
        const double now,
        const std::optional<std::pair<int, int>> newTricks = std::nullopt) -> void
    {
        text = newText;
        name = std::move(playerName);
        visibleUntil = now + DealNoticeSeconds;
        tricks = newTricks;
    }
};

// The quota and the current pause belong to the game, not to a deal.
struct GamePause {
    std::uint64_t id{};
    double since{}; // when this pause was first told: its notice fades in from there
    PlayerId pausedBy;
    std::uint32_t pausesLeft{};
    double resumeAt{}; // when this player may resume
    double resumeWait{}; // how long this player waits to resume, all in all: the cooldown of the notice
    double lockoutEndsAt{}; // when the opponents of the one who paused may resume: the countdown of the mark
    std::optional<double> reconnectHeldAt;
    bool hasState{};
    bool needsSnapshot{};
    bool suppressActionRelease{};
    std::optional<std::uint64_t> pressedId;
    bool isNoticePressed{}; // the press of `pressedId` began on the notice, not on the button
};

// The time of the game without its pauses, as the server counts it (GamePauseState::game_time_ms): `played` seconds at
// `since` (the window clock), counting on from there while it runs. It stands still while the game is paused, and from
// the end of the game on.
struct GameClock {
    double played{};
    double since{};
    bool isRunning{};
    bool hasState{};

    [[nodiscard]] auto seconds(const double now) const -> double
    { return isRunning ? played + std::max(0.0, now - since) : played; }

    auto set(const double seconds, const bool running, const double now) -> void
    {
        played = seconds;
        since = now;
        isRunning = running;
        hasState = true;
    }
};

inline constexpr auto ClockWarningSeconds = 20.0; // the turn is about to end: the clock turns yellow
inline constexpr auto ClockCriticalSeconds = 10.0; // the game is about to be lost: red, pulsing, ticking
// Less bonus than that is none: it can't be used for anything, and the bonus is over only with the game (when the turn
// is over too), so what is left of it after a turn played at its very end counts as nothing left
inline constexpr auto NoBonusSeconds = 1.0;

// The time control of the game as the server tells it (TurnClock): the turn of `playerId` has `turnLeft` seconds at
// `since` (the window clock), and every player their bonus, which runs once the turn is over. It counts down from there
// while it runs, never below 0, and stands still while the game is paused, between the turns and after the game.
struct TimeControl {
    // A short notice to the own player during their turn, over the table (drawTimeNotice)
    struct Notice {
        GameText title = GameText::None;
        GameText text = GameText::None; // under the title, None: no line
        bool isWarning{}; // red, else in the color of the bonus
        double since{};
        double until{};
    };

    PlayerId playerId; // whose clock runs: the one who acts, empty between the turns
    double turnLeft{};
    std::map<PlayerId, double> bonusLeft; // of every player, for `playerId` at `since`
    double turnSeconds{}; // the whole time of a turn
    double bonusSeconds{}; // the whole bonus of a player in the game
    double since{};
    bool isRunning{};
    bool hasState{};
    // what the own player has been told in their current turn
    bool hasToldBonus{};
    int lastTick{}; // the second of the last tick, 0: none yet
    Notice notice;

    [[nodiscard]] auto elapsed(const double now) const -> double
    { return isRunning ? std::max(0.0, now - since) : 0.0; }

    [[nodiscard]] auto turnOf(const PlayerId& id, const double now) const -> double
    { return id == playerId ? std::max(0.0, turnLeft - elapsed(now)) : 0.0; }

    [[nodiscard]] auto bonusOf(const PlayerId& id, const double now) const -> double
    {
        const auto it = bonusLeft.find(id);
        const auto bonus = it != std::end(bonusLeft) ? it->second : bonusSeconds;
        if (id != playerId) { return bonus; }
        return std::max(0.0, bonus - std::max(0.0, elapsed(now) - turnLeft));
    }

    // The clock stops where it is now
    auto hold(const double now) -> void
    {
        if (not isRunning) { return; }
        if (not std::empty(playerId)) {
            bonusLeft.insert_or_assign(playerId, bonusOf(playerId, now));
            turnLeft = turnOf(playerId, now);
        }
        since = now;
        isRunning = false;
    }

    auto tell(const GameText title, const GameText text, const bool isWarning, const double now) -> void
    { notice = {.title = title, .text = text, .isWarning = isWarning, .since = now, .until = now + 4.0}; }
};

// A game that ends before its last deal, because a player has run out of time (LostOnTime) or has left it
// (PlayerLeft), told to everyone at the table until they close it: who, and what it costs them in a match
struct GameOverWindow {
    enum class Reason : std::uint8_t { LostOnTime, Abandoned };

    bool isVisible{};
    Reason reason = Reason::LostOnTime;
    PlayerId playerId;
    PlayerName playerName;
    std::int32_t penalty{}; // what the player loses
    std::int32_t bonus{}; // what each of the others gets of it
    r::Rectangle rect; // where it is, see `drawGameOverWindow`
};

struct GameInput {
    struct CardPlay {
        PlayerId playerId;
        CardNameView card;
    };
    std::optional<CardPlay> cardPlay;
    std::optional<PlayerId> cardPress; // armed for this hand, not for the card originally pressed
    std::optional<std::vector<CardNameView>> downThree;
    bool offerInFlight{}; // practice offers and deal-wide declines wait for the server's reply
    bool offeredThisTurn{};
    std::uint64_t offeredThisTurnRevision{}; // changes with every change of the flag, so that a rollback can tell
    // These decisions don't necessarily echo to their sender. A rejected method can undo just its own edits.
    std::map<std::string_view, std::function<void()>, std::less<>> undo;
    std::uint64_t offerRevision{};
    std::uint64_t nextSeatDecisionId{};
};

struct PracticeReplay {
    std::deque<Message> messages;
    // The server returns the party after the final deal. Keep that transition and later lobby events off the table
    // until this browser has shown the deal and the player has closed the results.
    std::deque<Message> lobbyMessages;
    std::optional<TrickFinished> finishedTrick;
    double resumeAt{};
    bool awaitingSnapshot{}; // reconnect sends the table as it is now, not a series of live moves
    bool lobbyDismissed{};
    bool legacyLeaveRequested{};
};

// The windows of the client, which are stacked (`WindowStack`) and drawn over the scene from one table
// (`windowTable`)
enum class WindowId : std::uint8_t {
    Login,
    SignUp, // its terms of use first, then its fields
    LoginTerms, // the terms of use at a login of a user who hasn't accepted them yet
    RemoveFriend, // confirmation opened from the friends panel
    ScoreSheet,
    Scoreboard, // the overall scoreboard
    Ladder,
    VoiceVolume,
    Phrases,
    Settings,
    Logout, // the confirmation of the logout
    DeleteAccount,
    FindFriends, // the search of users to ask to be friends, opened from the friends panel
    Profile, // the avatar, the name and the password of the player, opened from the settings
    TalonDiscard, // the confirmation of the discard, or of going down three tricks
    GameOver, // a player has run out of time or has left: the game is over
    PartyPopUp, // an invitation to a party, or a notice about the party
    Announcement, // of the administrators: to everyone, or a message or a warning to the player
    Count,
};

inline constexpr auto WindowCount = static_cast<std::size_t>(WindowId::Count);

[[nodiscard]] constexpr auto windowIndex(const WindowId id) noexcept -> std::size_t
{ return static_cast<std::size_t>(id); }

// The stacking order of the windows, and who gets the mouse and the keys in this frame: the scene (the table, the
// lobby, the toolbar) or a window, and which one
struct WindowStack {
    // bottom to top, every window, closed ones too: a window that opens goes on top
    std::vector<WindowId> order = std::invoke([] {
        auto ids = std::vector<WindowId>{};
        for (auto i = 0uz; i < WindowCount; ++i) { ids.push_back(static_cast<WindowId>(i)); }
        return ids;
    });
    std::array<std::vector<r::Rectangle>, WindowCount> rects; // where each open window was drawn in the last frame
    std::array<bool, WindowCount> isOpen{}; // since the last look (at the start of the frame and before the windows)
    std::optional<WindowId> hovered; // the topmost open window under the mouse
    std::optional<WindowId> leftPressOwner; // empty when the press started on the scene
    bool isLeftGestureActive{}; // includes the release frame
    bool isCardGesture{}; // its release must not activate another scene control
    std::optional<WindowId> keyboard; // the topmost open window that takes the keys (typing, Enter)
    bool isDragging{}; // a window is moved by its title bar: nothing gets the mouse
    bool isMouseActive{}; // a button or the wheel of the mouse is used in this frame
    bool areSceneKeysFree = true; // no open window takes a key: the lobby and the table get Enter and Escape
};

struct Mic {
    std::string status;
    bool isError{};
    bool isMuted = true;
};

struct Voice {
    bool isMuted = true;
};

inline constexpr auto ToolbarButtonGap = BorderMargin / 5.f;
inline constexpr auto ClockIconSize = static_cast<int>(VirtualH / 42.f); // the icons of the clocks (drawClocks)

struct VoiceVolumeMenu {
    bool isVisible{};
    r::Rectangle box;
    static constexpr auto windowBoxW = layout::DialogW; // as the settings, the profile and the phrases
    bool moving{};
    r::Vector2 grabOffset{};
    r::Vector2 windowBoxPos = layout::leftColumn();
    std::optional<PlayerId> draggedPlayer; // the microphone uses our own ID
    int volumeAtPress{};

    auto hide() -> void
    {
        isVisible = false;
        moving = false;
        draggedPlayer.reset();
    }
};

[[nodiscard]] auto makeSound(const std::string_view filename) -> std::optional<r::Sound>
{
    if (const auto path = sounds(filename); std::filesystem::exists(path)) { return {path}; }
    return {};
}

[[nodiscard]] auto makeMusic(const std::string_view filename) -> std::optional<r::Music>
{
    if (const auto path = sounds(filename); std::filesystem::exists(path)) {
        auto music = r::Music{path};
        music.looping = true;
        return music;
    }
    return {};
}

// A short sound made here rather than loaded: the notes one after another (their pitch in Hz and how long they last
// in seconds), each one struck and fading out. For the clock of the turn, which has no file of its own.
[[nodiscard]] auto makeTone(const std::initializer_list<std::pair<float, float>> notes, const float volume)
    -> std::optional<r::Sound>
{
    static constexpr auto SampleRate = 44100;
    auto samples = std::vector<std::int16_t>{};
    for (const auto& [pitch, seconds] : notes) {
        const auto count = static_cast<int>(seconds * SampleRate);
        for (auto i = 0; i < count; ++i) {
            const auto t = static_cast<float>(i) / SampleRate;
            const auto attack = std::min(1.f, t / 0.003f); // no click at the start
            const auto release = std::min(1.f, (seconds - t) / 0.01f); // nor at the end
            const auto envelope = attack * release * std::exp(-t * 6.f / seconds);
            const auto value = volume * envelope * std::sin(2.f * std::numbers::pi_v<float> * pitch * t);
            samples.push_back(static_cast<std::int16_t>(std::lround(value * 32767.f)));
        }
    }
    if (std::empty(samples)) { return {}; }
    auto wave = ::Wave{
        .frameCount = static_cast<unsigned int>(std::size(samples)),
        .sampleRate = SampleRate,
        .sampleSize = 16,
        .channels = 1,
        .data = std::data(samples)};
    return r::Sound{wave}; // copies the samples
}

auto stopSound(std::optional<r::Sound>& sound) -> void;
auto pauseMusic(std::optional<r::Music>& music, bool& isPaused) -> void;
auto stopMusic(std::optional<r::Music>& music, bool& isPaused) -> void;
auto updateMusic(std::optional<r::Music>& music) -> void;
[[nodiscard]] auto isTalonTransferAnimating() -> bool;

enum class UiSound : std::uint8_t {
    Press,
    Select,
    Open,
    Close,
    Enable,
    Disable,
    Confirm,
    Cancel,
    Send,
    AddBot,
    FindMatch,
    Bid,
    Pass,
    Whist,
    Count,
};

struct Sound {
    // In UiSound order. The inner array deduces its size so a missing entry doesn't silently mute a control.
    std::array<std::optional<r::Sound>, std::to_underlying(UiSound::Count)> ui = std::array{
        makeSound("ui_press.wav"),
        makeSound("ui_select.wav"),
        makeSound("ui_open.wav"),
        makeSound("ui_close.wav"),
        makeSound("ui_enable.wav"),
        makeSound("ui_disable.wav"),
        makeSound("ui_confirm.wav"),
        makeSound("ui_cancel.wav"),
        makeSound("ui_send.wav"),
        makeSound("ui_add_bot.wav"),
        makeSound("ui_find_match.wav"),
        makeSound("ui_bid.wav"),
        makeSound("ui_pass.wav"),
        makeSound("ui_whist.wav")};
    std::deque<UiSound> pendingDecisions;
    std::optional<UiSound> playingDecision;
    std::optional<r::Sound> gameAboutToStarted; // of the game: `loadGameSounds`
    std::optional<r::Sound> gameStarted; // of the game: `loadGameSounds`
    std::optional<r::Sound> readyCheckAccepted = makeSound("ready_check_accepted.mp3");
    std::optional<r::Sound> readyCheckDeclined = makeSound("ready_check_declined.mp3");
    std::optional<r::Sound> readyCheckReceived = makeSound("ready_check_received.mp3");
    std::optional<r::Sound> readyCheckRequested = makeSound("ready_check_requested.mp3");
    std::optional<r::Sound> readyCheckSucceeded = makeSound("ready_check_succeeded.mp3");
    std::optional<r::Sound> dealCards; // of the game: `loadGameSounds`
    std::optional<r::Sound> placeCard; // of the game: `loadGameSounds`
    std::optional<r::Sound> collectTrick; // of the game: `loadGameSounds`
    std::optional<r::Sound> discardCards; // of the game: `loadGameSounds`
    // the clock of the own turn: the bonus time has started, no bonus is left at the start of the turn, and a tick a
    // second in the last seconds of the time
    std::optional<r::Sound> bonusTimeStarted = makeTone({{660.f, 0.09f}, {880.f, 0.16f}}, 0.35f);
    std::optional<r::Sound> noBonusTimeLeft = makeTone({{587.f, 0.12f}, {440.f, 0.22f}}, 0.35f);
    std::optional<r::Sound> clockTick = makeTone({{1320.f, 0.045f}}, 0.3f);
    std::optional<r::Music> soundTrack = makeMusic("sound_track.mp3");
    bool isSoundTrackPaused = false;

    // The sounds of the game come in a package of their own, loaded in the background after the deck
    // (`pref_on_game_sounds_ready`): the lobby doesn't wait for them, and a sound that is played before is not heard
    auto loadGameSounds() -> void
    {
        gameAboutToStarted = makeSound("game_about_to_start.mp3");
        gameStarted = makeSound("game_started.mp3");
        dealCards = makeSound("deal_cards.wav");
        placeCard = makeSound("place_card.mp3");
        collectTrick = makeSound("collect_trick.mp3");
        discardCards = makeSound("discard_cards.mp3");
    }

    // Let each choice be heard when several turns arrive together, particularly in practice.
    auto updateDecisionSounds() -> void
    {
        if (pendingDecisions.empty()) { return; }
        if (playingDecision) {
            const auto& sound = ui[std::to_underlying(*playingDecision)];
            if (sound and sound->IsPlaying()) { return; }
        }
        playingDecision = pendingDecisions.front();
        pendingDecisions.pop_front();
        if (auto& sound = ui[std::to_underlying(*playingDecision)]) { sound->Play(); }
    }

    auto withoutDecisionSounds() -> void
    {
        pendingDecisions.clear();
        if (playingDecision) { stopSound(ui[std::to_underlying(*playingDecision)]); }
        playingDecision.reset();
    }

    auto withoutSoundEffects() -> void
    {
        withoutDecisionSounds();
        for (auto& sound : ui) { stopSound(sound); }
        // TODO: add sounds to a container and replace with a loop
        stopSound(gameAboutToStarted);
        stopSound(gameStarted);
        stopSound(readyCheckAccepted);
        stopSound(readyCheckDeclined);
        stopSound(readyCheckReceived);
        stopSound(readyCheckRequested);
        stopSound(readyCheckSucceeded);
        stopSound(dealCards);
        stopSound(placeCard);
        stopSound(collectTrick);
        stopSound(discardCards);
        stopSound(bonusTimeStarted);
        stopSound(noBonusTimeLeft);
        stopSound(clockTick);
    }

    // what the player hears of a game about to start; stopped when they leave. `gameStartEpoch` changes with it, so
    // that a cue waiting to be played (`waitFor`) is dropped too.
    std::uint64_t gameStartEpoch{};

    auto withoutGameStartSounds() -> void
    {
        ++gameStartEpoch;
        stopSound(gameAboutToStarted);
        stopSound(gameStarted);
    }

    // and of the ready check before it, when they leave the table
    auto withoutTableSounds() -> void
    {
        withoutDecisionSounds();
        withoutGameStartSounds();
        stopSound(readyCheckAccepted);
        stopSound(readyCheckDeclined);
        stopSound(readyCheckReceived);
        stopSound(readyCheckRequested);
        stopSound(readyCheckSucceeded);
    }

    auto withoutMusic() -> void
    { pauseMusic(soundTrack, isSoundTrackPaused); }

    auto stopAllMusic() -> void
    { stopMusic(soundTrack, isSoundTrackPaused); }
};

// An announcement of the administrators to everyone, or their message or warning to the player. Or, at the login
// window, the whole of what they have written about a session that has ended or a login they don't let in (until when
// and why a ban lasts, the reason of a kick, the message of the maintenance), which the hint there has no room for.
struct AnnouncementWindow {
    std::int64_t id{};
    MarkdownLayout message;
    MarkdownView view;
    AnnouncementKind kind = AnnouncementKind::ANNOUNCEMENT_ALL;
    GameText title = GameText::None; // overrides the title of `kind`, e.g. MAINTENANCE
    double visibleUntil{}; // of the clock of the window; 0: until the player closes it
    bool isLoginNotice{}; // shown at the login window, without a session, until the player logs in
    r::Rectangle rect; // where it is, see `drawAnnouncementWindow`

    auto setText(std::string_view text) -> void;

    [[nodiscard]] auto isVisible() const -> bool
    { return not message.lines.empty(); }

    // an announcement is shown during a session, a notice of the login without one
    [[nodiscard]] auto isShownNow(const bool isLoggedIn) const -> bool
    { return isVisible() and isLoggedIn != isLoginNotice; }

    auto clear() -> void
    { *this = {}; }
};

struct TooltipRequest {
    std::string text;
    League league = LEAGUE_NONE; // the marked badge in the season guide, if shown

    auto operator=(std::string value) -> TooltipRequest&
    {
        text = std::move(value);
        league = LEAGUE_NONE;
        return *this;
    }

    auto operator==(const TooltipRequest&) const -> bool = default;
};

// A tooltip shows, as the browser's do, once the mouse has rested on what has it for a moment; then, while one is
// shown or was just now, the next one shows at once. A press hides it until the mouse rests again.
struct TooltipTiming {
    TooltipRequest request; // the tooltip asked for: what the mouse is on
    r::Vector2 restPos{}; // where the mouse rests
    double restSince{}; // since when
    bool isShown{};
    double hiddenAt = -1.0; // when a shown tooltip went away, for the next one to show at once
};

struct DecisionOddsOptionState {
    std::string key;
    int percent{};
    bool best{};
    OddsRecommendationReason reason = ODDS_REASON_NONE;
};

struct DecisionOddsState {
    PlayerId playerId;
    GameStage stage = GameStage::UNKNOWN;
    OddsMeasure measure = ODDS_MEASURE_NONE;
    std::vector<DecisionOddsOptionState> options;
    std::vector<CardNameView> discardCards;
    std::vector<CardNameView> recommendedDiscard;
    std::string recommendedDiscardContract;
    bool unavailable{};

    auto clear() -> void
    {
        playerId.clear();
        stage = GameStage::UNKNOWN;
        measure = ODDS_MEASURE_NONE;
        options.clear();
        discardCards.clear();
        recommendedDiscard.clear();
        recommendedDiscardContract.clear();
        unavailable = false;
    }
};

struct Context {
    r::Font fontS;
    r::Font fontM;
    r::Font fontL;
    r::Font initialFont;
    r::Font fontAwesome;
    r::Font fontAwesomeXL;
    // the eyes of the passwords, of the size they are drawn in: a glyph drawn much smaller isn't smooth
    r::Font fontEye;
    // the emblems of the leagues, of the sizes they are drawn in next to the names of fontS and fontM
    r::Font fontLeagueS;
    r::Font fontLeagueM;
    r::Font fontClockIcons; // the clock, the stopwatch and the pause of the clocks, of the size they are drawn in
    r::Font fontTimeIcons; // the hourglasses of the bonus time beside the circles of the players (drawTimeBadge)
    std::map<std::tuple<int, int, int, int>, r::Texture> badgeTextures; // by size and colors
    // The pictures of the players, by their versions (`avatarOf`): the ones drawn that the client doesn't have are
    // asked for in one AvatarRequest a frame, and asked for again only after a while (`AvatarRetryPeriod`)
    std::map<PlayerId, AvatarTexture> avatars;
    std::map<PlayerId, AvatarVersion> wantedAvatars; // drawn in this frame, not had
    std::map<PlayerId, std::pair<AvatarVersion, double>> requestedAvatars; // the version asked for, and when
    float scale = 1.f;
    float offsetX = 0.f;
    float offsetY = 0.f;
    int windowWidth = static_cast<int>(VirtualW);
    int windowHeight = static_cast<int>(VirtualH);
    r::Window window{windowWidth, windowHeight, "Preferans"};
    r::RenderTexture target{static_cast<int>(VirtualW), static_cast<int>(VirtualH)};
    r::AudioDevice audio;
    CardShineShader cardShineShader;
    Sound sound;
    Mic microphone;
    Voice voice;
    VoiceVolumeMenu voiceVolumeMenu;
    PlayerId myPlayerId;
    PlayerName myPlayerName;
    // Voice chat is for the players with a subscription, with each other: without one there are no mic and voice
    // buttons, and the microphone isn't asked for
    bool hasSubscription{};
    std::string password;
    std::string authToken;
    // the name and the password sent, handed to the browser's password manager once the server accepts them
    std::optional<std::pair<PlayerName, std::string>> credentialToRemember;
    // filled in by the browser's password manager, put into the fields of the login window
    std::optional<std::pair<PlayerName, std::string>> rememberedCredential;
    bool isLoggedIn{};
    bool isLoginInProgress{};
    bool isLoginPending{}; // the player has asked to log in, the server hasn't answered yet
    double pendingSince{}; // when the login or the sign-up was asked for
    AnnouncementWindow announcementWindow;
    GameText loginError = GameText::None; // why the login didn't work out, shown in its window
    std::string loginErrorDetail; // with it, what the server told: until when a ban lasts and why, say
    GameText loginNotice = GameText::None; // what the login window tells when it is shown again (an account deleted)
    mutable std::map<PlayerId, Player> players;
    std::vector<PlayerId> tableOrder;
    std::vector<PlayerId> gameOrder;
    std::unordered_map<PlayerId, int> ladderMmr;
    std::unordered_map<PlayerId, SeasonAwards> ladderAwards;
    int season{};
    TooltipRequest tooltip; // requested during a frame, drawn on top of everything at its end
    TooltipTiming tooltipTiming; // when the requested tooltip shows: once the mouse rests on what has it
    EMSCRIPTEN_WEBSOCKET_T ws{};
    int leftCardCount = 10;
    int bottomCardCount = 10;
    int rightCardCount = 10;
    bool pendingInitialDeal{};
    std::map<PlayerId, const Card*> cardsOnTable;
    std::vector<CardNameView> lastTrickOrTalon;
    double lastTrickOrTalonRevealStartedAt = 0.0;
    std::optional<LastTrickOrTalonTransition> lastTrickOrTalonTransition;
    std::vector<CardNameView> pendingLastTrickOrTalon;
    double pendingLastTrickOrTalonAt = 0.0;
    std::vector<CardNameView> pendingTalonReveal;
    double pendingTalonRevealUntil = 0.0;
    double pendingTalonRevealStartedAt = 0.0;
    PlayerId forehandId;
    PlayerId turnPlayerId;
    bool turnActionSeen{};
    bool isRestoringDeal{};
    BiddingMenu bidding;
    WhistingMenu whisting;
    HowToPlayMenu howToPlay;
    DecisionOddsState decisionOdds;
    bool practiceDecisionOdds = false;
    bool isDecisionOddsEnabled{};
    GameStage stage = GameStage::UNKNOWN;
    std::vector<CardNameView> discardedTalon;
    std::string leadSuit;
    PassGameTalon passGameTalon;
    CardNameView visiblePassGameTalonCard{};
    double visiblePassGameTalonStartedAt = 0.0;
    bool visiblePassGameTalonLanded = false;
    GameLang lang{};
    SettingsMenu settingsMenu;
    KeyInputs keyInputs;
    ScoreSheetMenu scoreSheet;
    PhrasesMenu phrasesMenu;
    Scoreboard scoreboard;
    LadderMenu ladderMenu;
    MiserCardsPanel miserCardsPanel;
    LogoutMessage logoutMessage;
    DeleteAccountWindow deleteAccountWindow;
    ProfileWindow profileWindow;
    SignUp signUp;
    LoginTerms loginTerms;
    // the player has just accepted the terms of use at a login: the login is asked for again, saying so
    bool acceptTermsOnLogin{};
    StartGameButton startGameButton;
    ReadyCheckPopUp readyCheckPopUp;
    std::uint64_t readyCheckRound{};
    std::uint64_t readyCheckHighWater{};
    PartyKind partyKind = PartyKind::PARTY;
    enum class LobbyAction { None, FindMatch, AddBot, LeavePractice };
    LobbyAction lobbyAction{};
    // The game of the match is over and the server has told the player to leave it: the client does once the end
    // screen of the game is over (`handleDealFinished`)
    bool leavesMatch{};
    // Players who have left stay in the local table view until its end screen closes (`removeDepartedPlayers`).
    std::vector<PlayerId> departedPlayers;
    FriendsPanel friendsPanel;
    FindFriendsWindow findFriendsWindow;
    PartyPopUp partyPopUp;
    float lobbyTop = VirtualH; // where the players of the lobby start, with their title: the pop-ups stay above it
    float titleBottom{}; // where the title of the game (PREFERANS) ends, in the lobby
    float lobbyButtonsTop{}; // where the buttons under the players of the lobby start (FIND MATCH, PLAY), 0 before
    TalonDiscardPopUp talonDiscardPopUp;
    OfferButton offerButton;
    OfferPopUp offerPopUp;
    OfferStatusMessage offerStatusMessage;
    bool declarerOffersBlocked{};
    bool defenderOffersBlocked{};
    GamePause gamePause;
    GameClock gameClock;
    TimeControl timeControl;
    GameOverWindow gameOverWindow;
    GameInput gameInput;
    PracticeReplay practiceReplay;
    WindowStack windows;
    Ping ping;
    std::string url;
    std::map<CardNameView, r::Vector2> cardPositions;
    std::vector<MovingCard> movingCards;
    std::vector<TalonTransferCard> talonTransfers;
    std::vector<CardNameView> talonTransferCards;
    PlayerId talonTransferPlayerId;
    std::vector<TalonDiscardCard> talonDiscards;
    std::vector<TrickCollectionCard> trickCollections;
    std::map<PlayerId, InitialDealAnimation> initialDealAnimations;
    std::map<PlayerId, HandRevealAnimation> handRevealAnimations;
    std::optional<HandReflowAnimation> myHandReflowAnimation;
    std::map<PlayerId, HandReflowAnimation> visibleHandReflowAnimations;
    std::map<PlayerId, HiddenHandReflowAnimation> hiddenHandReflowAnimations;
    std::optional<MyHandDiscardAnimation> myHandDiscardAnimation;
    bool showScoreSheetAfterTrickCollection = false;
    bool pendingDealerScoreSheet{};
    bool isGameFreezed{};
    double tick = 0.0;
    bool isGameStarted{};
    // Counts the games the client has dropped (it left or lost the seat, was logged out, the game ended): what a
    // callback that waits for a game to start, to be played or to end checks to know that it is still the same one
    std::uint64_t gameEpoch{};
    bool isGameOver{};
    bool isDealFinished{};

    auto clear() -> void
    {
        leftCardCount = 10;
        bottomCardCount = 10;
        rightCardCount = 10;
        pendingInitialDeal = false;
        cardsOnTable.clear();
        lastTrickOrTalon.clear();
        lastTrickOrTalonRevealStartedAt = 0.0;
        lastTrickOrTalonTransition.reset();
        pendingLastTrickOrTalon.clear();
        pendingLastTrickOrTalonAt = 0.0;
        pendingTalonReveal.clear();
        pendingTalonRevealUntil = 0.0;
        pendingTalonRevealStartedAt = 0.0;
        forehandId.clear();
        turnPlayerId.clear();
        turnActionSeen = false;
        isRestoringDeal = false;
        bidding.clear();
        whisting.clear();
        howToPlay.clear();
        decisionOdds.clear();
        stage = GameStage::UNKNOWN;
        discardedTalon.clear();
        leadSuit.clear();
        passGameTalon.clear();
        visiblePassGameTalonCard = {};
        visiblePassGameTalonStartedAt = 0.0;
        visiblePassGameTalonLanded = false;
        scoreSheet.isVisible = false;
        // keep `ladderMenu.isVisible` visible
        miserCardsPanel.clear();
        cardPositions.clear();
        movingCards.clear();
        talonTransfers.clear();
        talonTransferCards.clear();
        talonTransferPlayerId.clear();
        talonDiscards.clear();
        trickCollections.clear();
        initialDealAnimations.clear();
        handRevealAnimations.clear();
        myHandReflowAnimation.reset();
        visibleHandReflowAnimations.clear();
        hiddenHandReflowAnimations.clear();
        myHandDiscardAnimation.reset();
        showScoreSheetAfterTrickCollection = false;
        pendingDealerScoreSheet = false;
        isGameFreezed = false;
        isDealFinished = false;
        isGameOver = false;
        offerButton.clear();
        offerPopUp = {};
        offerStatusMessage.clear();
        declarerOffersBlocked = false;
        defenderOffersBlocked = false;
        gameInput = {};
        talonDiscardPopUp.isVisible = false;
        talonDiscardPopUp.isDownThreeTricks = false;
        for (auto& p : players | rv::values) { p.clear(); }
    }

    [[nodiscard]] auto localizeText(const GameText text) const -> std::string
    { return std::string{::pref::localizeText(text, lang)}; }

    [[nodiscard]] constexpr auto localizeBid(const std::string_view bid) const noexcept -> std::string_view
    {
        if (lang == GameLang::Russian) {
            if (bid == PREF_NINE_WT) { return PREF_NINE " БП"; }
            if (bid == PREF_MISER) { return pref::localizeText(GameText::Miser, lang); }
            if (bid == PREF_MISER_WT) { return "Миз.БП"; }
            if (bid == PREF_PASS) { return pref::localizeText(GameText::Pass, lang); }
        } else if (lang == GameLang::Ukrainian) {
            if (bid == PREF_NINE_WT) { return PREF_NINE " БП"; }
            if (bid == PREF_MISER) { return pref::localizeText(GameText::Miser, lang); }
            if (bid == PREF_MISER_WT) { return "Міз.БП"; }
            if (bid == PREF_PASS) { return pref::localizeText(GameText::Pass, lang); }
        }
        return bid;
    }

    [[nodiscard]] auto hasBots() const noexcept -> bool
    {
        return rng::any_of(players | rv::values, [&](const Player& player) {
            return player.isBot and not rng::contains(departedPlayers, player.id);
        });
    }

    [[nodiscard]] auto livePartySize() const noexcept -> std::size_t
    { return std::size(players) - std::size(departedPlayers); }

    [[nodiscard]] auto isLivePlayer(const PlayerId& id) const noexcept -> bool
    { return players.contains(id) and not rng::contains(departedPlayers, id); }

    [[nodiscard]] auto partyMaxPlayers() const noexcept -> std::size_t
    { return partyKind == PartyKind::PARTY and not hasBots() ? MaxPlayers : MinPlayers; }

    [[nodiscard]] auto canStartGame() const noexcept -> bool
    {
        if (isGameStarted and not gameOrder.empty()) {
            return std::size(gameOrder) >= MinPlayers and std::size(gameOrder) <= MaxPlayers;
        }
        return livePartySize() >= MinPlayers and livePartySize() <= partyMaxPlayers();
    }

    [[nodiscard]] auto isPartyFull() const noexcept -> bool
    { return livePartySize() >= partyMaxPlayers(); }

    [[nodiscard]] auto areAllPlayersJoined() const noexcept -> bool
    { return canStartGame(); }

    [[nodiscard]] auto fontSizeS() const noexcept -> float
    { return fontSize(fontS); }

    [[nodiscard]] auto fontSizeM() const noexcept -> float
    { return fontSize(fontM); }

    [[nodiscard]] auto fontSizeL() const noexcept -> float
    { return fontSize(fontL); }

    [[nodiscard]] auto fontSizeXL() const noexcept -> float
    { return fontSize(fontAwesomeXL); }

    [[nodiscard]] auto player(const PlayerId& playerId) const -> Player&
    {
        assert(players.contains(playerId) and "player exists");
        return players[playerId];
    }

    [[nodiscard]] auto myPlayer() const -> Player&
    { return player(myPlayerId); }
};

[[nodiscard]] auto ctx() -> Context&
{
    static auto ctx = Context{};
    return ctx;
}

// How many pixels of the frame a pixel of the virtual screen is
[[nodiscard]] auto frameScale() -> float
{ return ctx().scale; }

// Draws only in the rectangle, in the coordinates of the virtual screen (raylib's is in pixels of the frame)
auto beginClip(const auto x, const auto y, const auto width, const auto height) -> void
{
    const auto scale = ctx().scale;
    const auto [x0, y0] = std::pair{static_cast<float>(x) * scale, static_cast<float>(y) * scale};
    const auto [x1, y1] = std::pair{x0 + static_cast<float>(width) * scale, y0 + static_cast<float>(height) * scale};
    const auto left = static_cast<int>(std::floor(x0));
    const auto top = static_cast<int>(std::floor(y0));
    BeginScissorMode(
        left,
        top,
        std::max(1, static_cast<int>(std::ceil(x1)) - left),
        std::max(1, static_cast<int>(std::ceil(y1)) - top));
}

// The window goes on top of the others, except that the game-over notice stays above the score sheet.
auto raiseWindow(const WindowId id) -> void
{
    auto& order = ctx().windows.order;
    if (const auto it = rng::find(order, id); it != std::end(order)) {
        std::rotate(it, std::next(it), std::end(order));
        if (id == WindowId::ScoreSheet and ctx().gameOverWindow.isVisible) {
            const auto popup = rng::find(order, WindowId::GameOver);
            std::rotate(popup, std::prev(std::end(order)), std::end(order));
        }
    }
}

// A left click stays with the window or scene where it began. The pointer must still be over that surface.
[[nodiscard]] auto mouseTargets(const std::optional<WindowId> id) -> bool
{
    const auto& windows = ctx().windows;
    return not windows.isDragging
        and windows.hovered == id
        and (id != WindowId::PartyPopUp or not ctx().partyPopUp.replacedDuringPress)
        and (not windows.isLeftGestureActive or windows.leftPressOwner == id);
}

[[nodiscard]] auto ownsMouse(const WindowId id) -> bool
{ return mouseTargets(id); }

[[nodiscard]] auto sceneOwnsMouse() -> bool
{ return mouseTargets(std::nullopt) and not(ctx().windows.isCardGesture and IsMouseButtonReleased(MOUSE_LEFT_BUTTON)); }

[[nodiscard]] auto gameActionBlocked() -> bool
{
    const auto& pause = ctx().gamePause;
    return pause.id != 0
        or pause.needsSnapshot
        or not ctx().ws
        or ctx().practiceReplay.awaitingSnapshot
        or not std::empty(ctx().practiceReplay.messages)
        or ctx().isDealFinished
        or ctx().gameInput.offerInFlight
        or ctx().gameInput.downThree.has_value();
}

[[nodiscard]] auto gameActionReleaseBlocked() -> bool
{ return gameActionBlocked() or (ctx().gamePause.suppressActionRelease and ctx().windows.isLeftGestureActive); }

// The keys are for this window (typing, Enter, Tab, the arrows): it is the topmost open window that takes them.
// Escape is not among them: it closes one window, see `beginWindowFrame`.
[[nodiscard]] auto hasKeyboard(const WindowId id) -> bool
{ return ctx().windows.keyboard == id; }

// A key of the scene (the lobby: Enter is PLAY or ACCEPT, Escape is CANCEL or DECLINE; the table: Escape hides the
// offer), unless an open window takes keys: they are of that window then
[[nodiscard]] auto isSceneKeyPressed(const int key) -> bool
{ return ctx().windows.areSceneKeysFree and r::Keyboard::IsKeyPressed(key); }

// The window has drawn this (of several, e.g., the login and its switch button): the mouse over it is over the window
// in the next frame
auto addWindowRect(const WindowId id, const r::Rectangle& rect) -> void
{ ctx().windows.rects[windowIndex(id)].push_back(rect); }

[[nodiscard]] auto displayedAtlasDeck() noexcept -> bool&
{
    static auto atlas = ctx().settingsMenu.loadedDeck == "atlas";
    return atlas;
}

[[nodiscard]] auto isAtlasDeck() noexcept -> bool
{ return displayedAtlasDeck(); }

[[nodiscard]] auto isEnglishCardLanguage() noexcept -> bool
{ return ctx().settingsMenu.loadedLang == "english"; }

auto loadCardShineShader() -> void
{
    auto& cardShineShader = ctx().cardShineShader;
    cardShineShader.shader = LoadShader(nullptr, shaders("card_shine.fs").c_str());
    cardShineShader.isLoaded = IsShaderValid(cardShineShader.shader);
    if (not cardShineShader.isLoaded) {
        PREF_E("failed to load card shine shader");
        return;
    }
    cardShineShader.timeLoc = GetShaderLocation(cardShineShader.shader, "uTime");
    cardShineShader.cardSizeLoc = GetShaderLocation(cardShineShader.shader, "uCardSize");
}

auto initAudioEngine() -> void;
auto syncAudioPeers() -> void;
auto teardownAudioEngine() -> void;
bool voiceSignalingReady = false;
[[nodiscard]] auto isTalonDiscardSelected(CardNameView name) -> bool;
[[nodiscard]] auto sideHandGapY(int cardCount, int tricksTaken) -> float;
auto removeCardsFromHand(Player& player, const std::vector<CardNameView>& cardNames) -> void;
auto handleTalonCardClick(std::list<const Card*>& hand) -> void;
auto applyPendingTalonReveal() -> void;
auto applyPendingLastTrickOrTalon() -> void;
auto triggerLastTrickOrTalonReveal() -> void;
auto setLastTrickOrTalon(std::vector<CardNameView> cards) -> void;

[[nodiscard]] auto isPractice() -> bool
{ return ctx().partyKind == PartyKind::PRACTICE; }

[[nodiscard]] auto hasOtherHuman() -> bool
{
    return rng::any_of(ctx().players | rv::values, [](const Player& player) {
        return not player.isBot and player.id != ctx().myPlayerId;
    });
}

[[nodiscard]] auto isDecisionOddsActive() -> bool
{ return ctx().hasSubscription and isPractice() and not hasOtherHuman() and ctx().isDecisionOddsEnabled; }

[[nodiscard]] auto voiceAvailable() -> bool
{ return ctx().hasSubscription and not isPractice() and ctx().settingsMenu.voiceChat; }

[[nodiscard]] auto phrasesAvailable() -> bool
{ return not isPractice() or hasOtherHuman(); }

[[nodiscard]] auto lobbyActionAvailable() -> bool
{ return ctx().ws != 0 and ctx().lobbyAction == Context::LobbyAction::None; }

[[nodiscard]] auto canAddBot() -> bool
{
    return ctx().isLoggedIn
        and not ctx().isGameStarted
        and lobbyActionAvailable()
        and ctx().partyKind == PartyKind::PARTY
        and std::size(ctx().players) < MinPlayers;
}

auto playSound(std::optional<r::Sound>& sound) -> void
{
    if (not sound or not ctx().settingsMenu.soundEffects) { return; }
    sound->Play();
}

auto playSound(const UiSound sound) -> void
{ playSound(ctx().sound.ui[std::to_underlying(sound)]); }

auto playDecisionSound(const UiSound sound) -> void
{
    if (not ctx().settingsMenu.soundEffects) { return; }
    ctx().sound.pendingDecisions.push_back(sound);
    ctx().sound.updateDecisionSounds();
}

[[nodiscard]] auto withClickSound(const bool clicked, const UiSound sound) -> bool
{
    if (clicked) { playSound(sound); }
    return clicked;
}

[[nodiscard]] auto switchSound(const bool turningOn) -> UiSound
{ return turningOn ? UiSound::Enable : UiSound::Disable; }

[[nodiscard]] auto menuSound(const bool isOpen) -> UiSound
{ return isOpen ? UiSound::Close : UiSound::Open; }

auto toggleControl(bool& isOn) -> void
{
    isOn = not isOn;
    playSound(switchSound(isOn));
}

auto playMusic(std::optional<r::Music>& music, bool& isPaused) -> void
{
    if (not music or not ctx().settingsMenu.music) { return; }
    if (music->IsPlaying()) { return; }
    if (isPaused) {
        music->Resume();
    } else {
        music->Play();
    }
    isPaused = false;
}

auto stopSound(std::optional<r::Sound>& sound) -> void
{
    if (not sound) { return; }
    sound->Stop();
}

auto pauseMusic(std::optional<r::Music>& music, bool& isPaused) -> void
{
    if (not music or isPaused or not music->IsPlaying()) { return; }
    music->Pause();
    isPaused = true;
}

auto stopMusic(std::optional<r::Music>& music, bool& isPaused) -> void
{
    if (not music) { return; }
    music->Stop();
    isPaused = false;
}

auto updateMusic(std::optional<r::Music>& music) -> void
{
    if (not music) { return; }
    music->Update();
}

[[nodiscard]] auto players() -> decltype(auto)
{ return ctx().players | rv::values; }

auto setPlayerTricksTaken(
    const PlayerId& playerId,
    const int tricksTaken,
    const double delayMs = 0.0,
    const TricksTakenAnimation::Axis axis = TricksTakenAnimation::Axis::Vertical) -> void
{
    auto& player = ctx().player(playerId);
    if (tricksTaken > player.tricksTaken) {
        player.tricksTakenAnimation = TricksTakenAnimation{
            .from = player.tricksTaken,
            .to = tricksTaken,
            .startedAt = emscripten_get_now() + std::max(delayMs, 0.0),
            .durationMs = TricksTakenAnimationDurationMs,
            .axis = axis};
    } else if (tricksTaken != player.tricksTaken) {
        player.tricksTakenAnimation.reset();
    }
    player.tricksTaken = tricksTaken;
}

struct AnimatedTrickCounter {
    std::string text;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
};

[[nodiscard]] auto animatedTrickCounter(const Player& player) -> AnimatedTrickCounter
{
    auto& livePlayer = ctx().player(player.id);
    const auto counterText
        = [](const int count) { return count == 0 ? std::string{} : std::string{prettifyNumber(count)}; };
    if (!livePlayer.tricksTakenAnimation.has_value()) { return {.text = counterText(livePlayer.tricksTaken)}; }
    const auto& animation = *livePlayer.tricksTakenAnimation;
    const auto progress
        = static_cast<float>(std::clamp((emscripten_get_now() - animation.startedAt) / animation.durationMs, 0.0, 1.0));
    if (progress >= 1.0f) {
        livePlayer.tricksTakenAnimation.reset();
        return {.text = counterText(livePlayer.tricksTaken)};
    }
    if (progress < 0.5f) {
        const auto phaseProgress = easeInOutCubic(progress * 2.0f);
        return {.text = counterText(animation.from), .scaleX = 1.0f - phaseProgress, .scaleY = 1.0f};
    }
    const auto phaseProgress = easeInOutCubic((progress - 0.5f) * 2.0f);
    return {.text = counterText(animation.to), .scaleX = phaseProgress, .scaleY = 1.0f};
}

[[nodiscard]] auto loadFromLocalStorage(const std::string_view key) -> std::string
{
    char buffer[128] = {};
    const auto keyWithPrefix = fmt::format("{}{}", LocalStoragePrefix, key);

    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM(
        {
            const key = UTF8ToString($2);
            const value = localStorage.getItem(key) || "";
            stringToUTF8(value, $0, $1);
        },
        buffer,
        sizeof(buffer),
        keyWithPrefix.c_str());
#pragma GCC diagnostic pop
    // clang-format on
    return {buffer};
}

auto saveToLocalStorage(const std::string_view key, const std::string_view value) -> void
{
    const auto js = fmt::format("localStorage.setItem('{}{}', '{}');", LocalStoragePrefix, key, value);
    PREF_DD(key);
    emscripten_run_script(js.c_str());
}

auto removeFromLocalStorage(const std::string_view key) -> void
{
    const auto js = fmt::format("localStorage.removeItem('{}{}');", LocalStoragePrefix, key);
    emscripten_run_script(js.c_str());
}

auto loadFromLocalStoragePlayerId() -> void
{ ctx().myPlayerId = loadFromLocalStorage(PlayerIdStorageKey); }

auto saveToLocalStoragePlayerId() -> void
{ saveToLocalStorage(PlayerIdStorageKey, ctx().myPlayerId); }

auto removeFromLocalStoragePlayerId() -> void
{ removeFromLocalStorage(PlayerIdStorageKey); }

auto loadFromLocalStoragePlayerName() -> void
{ ctx().myPlayerName = loadFromLocalStorage(PlayerNameStorageKey); }

auto saveToLocalStoragePlayerName() -> void
{ saveToLocalStorage(PlayerNameStorageKey, ctx().myPlayerName); }

auto loadFromLocalStorageAuthToken() -> void
{ ctx().authToken = loadFromLocalStorage(AuthTokenStorageKey); }

auto saveToLocalStorageAuthToken() -> void
{ saveToLocalStorage(AuthTokenStorageKey, ctx().authToken); }

auto removeFromLocalStorageAuthToken() -> void
{ removeFromLocalStorage(AuthTokenStorageKey); }

auto saveToCookie(const std::string_view key, const std::string_view value, const std::int32_t maxAgeSec) -> void
{
    const auto name = fmt::format("{}{}", LocalStoragePrefix, key);
    const auto content = std::string{value};
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM(
        {
            const secure = location.protocol === "https:" ? "; Secure" : "";
            document.cookie = UTF8ToString($0) + "=" + encodeURIComponent(UTF8ToString($1))
                + "; path=/; max-age=" + $2 + "; SameSite=Strict" + secure;
        },
        name.c_str(),
        content.c_str(),
        maxAgeSec);
#pragma GCC diagnostic pop
    // clang-format on
}

auto saveSessionCookies() -> void
{
    constexpr auto MaxAgeSec = 400 * 24 * 60 * 60; // browsers cap cookie lifetime at 400 days
    saveToCookie(PlayerIdStorageKey, ctx().myPlayerId, MaxAgeSec);
    saveToCookie(AuthTokenStorageKey, ctx().authToken, MaxAgeSec);
}

auto removeSessionCookies() -> void
{
    saveToCookie(PlayerIdStorageKey, "", 0);
    saveToCookie(AuthTokenStorageKey, "", 0);
}

// The browser's password manager, through the Credential Management API. The login window is drawn on the canvas,
// so the browser sees no password field to offer to save: it is handed the name and the password instead, and keeps
// them as it keeps those of the web pages (asking the player first). Chromium only, and only in a secure context
// (https or localhost); elsewhere the player isn't offered to remember the password.
[[nodiscard]] auto canRememberPassword() -> bool
{
    // clang-format off
    static const auto result = EM_ASM_INT({
        return (window.isSecureContext && 'PasswordCredential' in window && !!navigator.credentials) ? 1 : 0;
    }) != 0;
    // clang-format on
    return result;
}

// Offered to the browser to remember: it asks the player whether to save it (or update the one it has)
auto storePasswordCredential(const PlayerNameView name, const std::string_view password) -> void
{
    if (not canRememberPassword()) { return; }
    const auto nameStr = std::string{name};
    const auto passwordStr = std::string{password};
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM(
        {
            try {
                const name = UTF8ToString($0);
                const credential = new PasswordCredential({ id: name, name: name, password: UTF8ToString($1) });
                navigator.credentials.store(credential).catch(function() {});
            } catch (_) {}
        },
        nameStr.c_str(),
        passwordStr.c_str());
#pragma GCC diagnostic pop
    // clang-format on
}

// What the browser has remembered, if anything: comes later, to `pref_on_password_credential`. After a logout the
// browser asks the player which one (or shows nothing) rather than giving it by itself.
auto requestPasswordCredential() -> void
{
    if (not canRememberPassword()) { return; }
    // clang-format off
    EM_ASM({
        navigator.credentials.get({ password: true, mediation: 'optional' })
            .then(credential => {
                if (credential && credential.type === 'password' && credential.password) {
                    Module.ccall('pref_on_password_credential', null, ['string', 'string'],
                                 [credential.id, credential.password]);
                }
            })
            .catch(function() {});
    });
    // clang-format on
}

// After a logout the password isn't given to the game without the player choosing it
auto preventSilentPasswordAccess() -> void
{
    if (not canRememberPassword()) { return; }
    EM_ASM({ navigator.credentials.preventSilentAccess().catch(function(){}); });
}

[[nodiscard]] auto isPlayerTurn(const PlayerId& playerId) -> bool
{ return not std::empty(ctx().turnPlayerId) and ctx().turnPlayerId == playerId; }

[[nodiscard]] auto isMyTurn() -> bool
{ return isPlayerTurn(ctx().myPlayerId); }

[[nodiscard]] auto isOpenNonPassGame() -> bool;
[[nodiscard]] auto isTwoDefendersOpenMiserOrTen() -> bool;
[[nodiscard]] auto isDeclarer(const Player& player) -> bool;
[[nodiscard]] auto isActiveWhister(const Player& player) -> bool;
[[nodiscard]] auto isOfferPending() -> bool;
[[nodiscard]] auto shouldRespondToOffer(const PlayerId& requesterId) -> bool;

[[nodiscard]] auto areOffersBlockedFor(const Player& player) -> bool
{
    return (ctx().declarerOffersBlocked and isDeclarer(player))
        or (ctx().defenderOffersBlocked and isActiveWhister(player));
}

[[nodiscard]] auto areMyOffersBlocked() -> bool
{ return areOffersBlockedFor(ctx().myPlayer()); }

[[nodiscard]] auto isSomeonePlayingOnBehalfOf(const PlayerId& playerId) -> bool
{ return not std::empty(playerId) and rng::any_of(players(), equalTo(playerId), &Player::playsOnBehalfOf); }

[[nodiscard]] auto isSomeonePlayingOnMyBehalf() -> bool
{ return isSomeonePlayingOnBehalfOf(ctx().myPlayerId); }

[[nodiscard]] auto isPlayerTurnOnBehalfOfSomeone(const PlayerId& playerId) -> bool
{
    return not std::empty(ctx().turnPlayerId)
        and not std::empty(playerId)
        and ctx().turnPlayerId == ctx().player(playerId).playsOnBehalfOf;
}

[[nodiscard]] auto isMyTurnOnBehalfOfSomeone() -> bool
{ return isPlayerTurnOnBehalfOfSomeone(ctx().myPlayerId); }

struct TableSeats {
    PlayerId bottom;
    PlayerId left;
    PlayerId right;
    std::optional<PlayerId> top;
};

[[nodiscard]] auto tableSeatOrder() -> std::vector<PlayerId>
{
    const auto count = std::size(ctx().players);
    if (ctx().isGameStarted
        and not ctx().gameOrder.empty()
        and rng::contains(ctx().gameOrder, ctx().myPlayerId)
        and rng::all_of(ctx().gameOrder, [](const auto& id) { return ctx().players.contains(id); })) {
        return ctx().gameOrder;
    }
    if (std::size(ctx().tableOrder) == count and rng::contains(ctx().tableOrder, ctx().myPlayerId)) {
        return ctx().tableOrder;
    }
    auto fallback = std::vector<PlayerId>{};
    fallback.reserve(count);
    for (const auto& playerId : ctx().players | rv::keys) { fallback.push_back(playerId); }
    return fallback;
}

[[nodiscard]] auto isFourPlayerGame() -> bool
{ return std::size(tableSeatOrder()) == MaxPlayers; }

[[nodiscard]] auto dealerId() -> std::optional<PlayerId>
{
    if (not isFourPlayerGame() or std::empty(ctx().forehandId)) { return std::nullopt; }
    const auto order = tableSeatOrder();
    const auto it = rng::find(order, ctx().forehandId);
    if (it == order.end()) { return std::nullopt; }
    return it == order.begin() ? order.back() : *std::prev(it);
}

[[nodiscard]] auto isDealer(const PlayerId& playerId) -> bool
{
    const auto dealer = dealerId();
    return dealer and *dealer == playerId;
}

[[nodiscard]] auto getTableSeats() -> TableSeats
{
    assert(ctx().canStartGame());
    const auto order = tableSeatOrder();
    const auto it = rng::find(order, ctx().myPlayerId);
    assert(it != order.end());
    const auto selfIndex = static_cast<std::size_t>(std::distance(order.begin(), it));
    const auto n = std::size(order);
    if (n == MaxPlayers) {
        const auto hidden = dealerId().value_or(order[(selfIndex + 2) % n]);
        auto active = std::vector<PlayerId>{};
        active.reserve(ActivePlayers);
        for (const auto& id : order) {
            if (id != hidden) { active.push_back(id); }
        }
        const auto bottomId = hidden == ctx().myPlayerId ? order[(selfIndex + 2) % n] : ctx().myPlayerId;
        const auto bottomIt = rng::find(active, bottomId);
        assert(bottomIt != active.end());
        const auto bottomIdx = static_cast<std::size_t>(std::distance(active.begin(), bottomIt));
        return {
            .bottom = active[bottomIdx],
            .left = active[(bottomIdx + 1) % ActivePlayers],
            .right = active[(bottomIdx + 2) % ActivePlayers],
            .top = hidden,
        };
    }
    return {
        .bottom = order[selfIndex],
        .left = order[(selfIndex + 1) % n],
        .right = order[(selfIndex + 2) % n],
        .top = std::nullopt,
    };
}

[[nodiscard]] auto getOpponentIds() -> std::pair<PlayerId, PlayerId>
{
    const auto seats = getTableSeats();
    return {seats.left, seats.right};
}

[[nodiscard]] auto opponentCardCount(const PlayerId& playerId) -> int
{
    const auto seats = getTableSeats();
    if (playerId == seats.left) { return ctx().leftCardCount; }
    if (playerId == seats.right) { return ctx().rightCardCount; }
    if (playerId == seats.bottom and playerId != ctx().myPlayerId) { return ctx().bottomCardCount; }
    return 0;
}

auto setOpponentCardCount(const PlayerId& playerId, const int count) -> void
{
    const auto seats = getTableSeats();
    if (playerId == seats.left) {
        ctx().leftCardCount = count;
    } else if (playerId == seats.right) {
        ctx().rightCardCount = count;
    } else if (playerId == seats.bottom and playerId != ctx().myPlayerId) {
        ctx().bottomCardCount = count;
    }
}

// The last trick or the talon: small cards in the corner at the left of the own hand, centered under the column of the
// opponent at the left, each in a slot as wide as the glyph of its card, a bit less (drawLastTrickOrTalonCards)
inline constexpr auto LastTrickOrTalonCenterX = CardBorderMargin + CardWidth * 0.5f;
inline constexpr auto LastTrickOrTalonCardH = CardHeight / 2.5f;
inline constexpr auto LastTrickOrTalonCardW = LastTrickOrTalonCardH * CardAspectRatio;

[[nodiscard]] auto lastTrickOrTalonScale() -> float
{ return LastTrickOrTalonCardH / fontSize(ctx().fontL); }

[[nodiscard]] auto lastTrickOrTalonSlotWidth(const CardNameView card) -> float
{
    static constexpr auto slotCompression = 0.84f;
    const auto glyph = GetGlyphInfo(ctx().fontL, cardNameCodepoint(card));
    const auto advance = glyph.advanceX > 0 ? static_cast<float>(glyph.advanceX) //
                                            : fontSize(ctx().fontL) * 0.5f;
    return advance * lastTrickOrTalonScale() * slotCompression;
}

[[nodiscard]] auto lastTrickOrTalonWidth(const std::vector<float>& slotWidths) -> float
{
    const auto spacings = static_cast<float>(std::max<std::ptrdiff_t>(std::ssize(slotWidths) - 1, 0));
    return rng::fold_left(slotWidths, 0.f, std::plus{}) + FontSpacing * lastTrickOrTalonScale() * spacings;
}

// Where the cards there end at the right at most: a trick of the widest ones, with the card of the talon that the trick
// of an all-pass game takes along (handleTrickFinished). The opponent at the left has their cards and their bid above
// them, no wider.
[[nodiscard]] auto lastTrickRightX() -> float
{
    auto widest = 0.f;
#define PREF_X(PREF_CARD_NAME) widest = std::max(widest, lastTrickOrTalonSlotWidth(PREF_CARD_NAME));
    PREF_CARDS
#undef PREF_X
    const auto width = lastTrickOrTalonWidth(std::vector(NumberOfPlayers + 1, widest));
    // the card is centered in the last slot, and may be wider than it
    return LastTrickOrTalonCenterX + width * 0.5f + std::max(0.f, LastTrickOrTalonCardW - widest) * 0.5f;
}

// The circle beside a name (the picture, or the first letter of the name) and the gap between them, of the height of
// the text (drawPlayerName)
inline constexpr auto PlayerPictureSide = 1.6f;
inline constexpr auto PlayerPictureGap = 0.4f;

// How thick a ring on the edge of the circle of a player is (drawPlayerCircle), of its radius
inline constexpr auto PlayerRingThickness = 0.12f;

// How much of that ring is out of the circle (drawPlayerCircle), of its thickness
inline constexpr auto PlayerRingOutside = 0.4f;

namespace handTurnAura {
inline constexpr auto FrameInset = 18.f;
inline constexpr auto FramePulse = 8.f;
inline constexpr auto CornerThickness = CardWidth / 24.f;
inline constexpr auto FrameThickness = CardWidth / 45.f;

[[nodiscard]] auto maxOutset() -> float
{
    // Adding to a rectangle expands it by half that amount on each side.
    return (FrameInset + FramePulse) * 0.5f + std::max(FrameThickness, CornerThickness * 0.5f) + smooth::Feather;
}
} // namespace handTurnAura

[[nodiscard]] auto trickCounterFontSize() -> int
{ return static_cast<int>(ctx().fontSizeL() * 0.85f); }

// From the right of the own name to the first card. Keep space for the aura at its widest and for the counter
// centered under the name, even before the first trick or while someone else is playing.
[[nodiscard]] auto myNameGap(const r::Vector2& nameSize) -> float
{
    // The circled digits in the large font all have the same advance.
    const auto trickWidth
        = MeasureTextEx(ctx().fontL, PREF_NUMBER_10, static_cast<float>(trickCounterFontSize()), FontSpacing).x;
    const auto trickOverhang = std::max(0.f, (trickWidth - nameSize.x) * 0.5f);
    const auto auraGap = handTurnAura::maxOutset() + smooth::Feather; // one pixel of air after the soft edge
    return std::max(nameSize.y * 0.5f, auraGap + trickOverhang);
}

// How wide the own name is at the left of the hand (drawPlayerName, in the default font): the circle with its ring,
// the gap to it, the text and room for the counter and aura. The circle is there with or without a picture, and the
// ring takes its room whether it is on or not: so the hand stays where it is during the whole game, whoever's
// turn it is, and whatever comes first of a new deal, its cards (which fly to their places in the hand at once) or who
// is the forehand.
[[nodiscard]] auto myNameWidth() -> float
{
    const auto& player = ctx().player(getTableSeats().bottom);
    const auto& font = ctx().fontM;
    const auto size = MeasureTextEx(font, player.name.c_str(), fontSize(font), FontSpacing);
    const auto circle = PlayerPictureSide * (1.f + PlayerRingThickness * PlayerRingOutside * 0.5f);
    return size.x + size.y * (PlayerPictureGap + circle) + myNameGap(size);
}

struct MyHandLayout {
    float left{}; // of the first card
    float gapX{}; // from a card to the next one
};

// The own hand, at the bottom, centered as the cards in the middle of the table. The own name at its left mustn't reach
// what is at its height under the opponent at the left (the last trick or the talon, their bid above it), and neither
// the name nor its picture get smaller. So the hand begins where the name ends at the least: its cards get closer to
// each other, the hand still centered, as long as their corners stay readable. A longer name moves the hand to the
// right as much as it needs, its right end no further than usual (the toolbar is there), its cards closer still.
[[nodiscard]] auto myHandLayout(const std::size_t cardCount) -> MyHandLayout
{
    const auto count = std::max(cardCount, 1uz);
    const auto gapX = handCardGapX(count);
    const auto gaps = static_cast<float>(count - 1);
    const auto width = gaps * gapX + CardWidth;
    const auto left = (VirtualW - width) * 0.5f;
    const auto minLeft = lastTrickRightX() + ctx().fontSizeM() * 0.5f + myNameWidth();
    if (left >= minLeft) { return {left, gapX}; }
    if (count == 1) { return {minLeft, gapX}; }
    // the index in the corner of a card and a margin
    static constexpr auto readableGapX = CardWidth * 0.35f;
    // the corners still visible, however long the name
    static constexpr auto minGapX = CardWidth * 0.3f;
    if (const auto centeredGapX = (VirtualW - minLeft * 2.f - CardWidth) / gaps; centeredGapX >= readableGapX) {
        return {minLeft, centeredGapX};
    }
    const auto rightEndGapX = (left + width - minLeft - CardWidth) / gaps;
    return {minLeft, std::max(minGapX, std::min(readableGapX, rightEndGapX))};
}

struct PlaySlots {
    r::Vector2 top;
    r::Vector2 left;
    r::Vector2 right;
    r::Vector2 bottom;
};

[[nodiscard]] auto playSlots() -> const PlaySlots&
{
    static const PlaySlots slots = std::invoke([] {
        static constexpr auto cardSpacing = CardWidth * 0.1f;
        const auto centerPos = r::Vector2{VirtualW * 0.5f, (VirtualH - MyCardBorderMarginY - CardHeight) * 0.5f};
        const auto topBottomX = centerPos.x - CardWidth * 0.5f;
        const auto leftRightY = centerPos.y - CardHeight * 0.5f;
        const auto topPlayPos = r::Vector2{topBottomX, centerPos.y - cardSpacing - CardHeight};
        const auto bottomPlayPos = r::Vector2{topBottomX, centerPos.y + cardSpacing};
        const auto leftPlayPos = r::Vector2{centerPos.x - CardWidth * 0.5f - cardSpacing - CardWidth, leftRightY};
        const auto rightPlayPos = r::Vector2{centerPos.x + cardSpacing + CardWidth * 0.5f, leftRightY};
        return PlaySlots{topPlayPos, leftPlayPos, rightPlayPos, bottomPlayPos};
    });
    return slots;
}

[[nodiscard]] auto playedCardPosition(const PlayerId& playerId) -> std::optional<r::Vector2>
{
    if (std::empty(playerId) or not ctx().canStartGame()) { return std::nullopt; }
    const auto seats = getTableSeats();
    const auto& slots = playSlots();
    if (playerId == seats.left) { return slots.left; }
    if (playerId == seats.right) { return slots.right; }
    if (playerId == seats.bottom) { return slots.bottom; }
    return std::nullopt;
}

[[nodiscard]] auto handAnchor(const PlayerId& playerId) -> std::optional<r::Vector2>
{
    if (std::empty(playerId) or not ctx().canStartGame()) { return std::nullopt; }
    const auto seats = getTableSeats();
    if (playerId == seats.bottom) {
        const auto& player = ctx().player(playerId);
        const auto count = not std::empty(player.hand)
            ? std::size(player.hand)
            : static_cast<std::size_t>(std::max(1, opponentCardCount(playerId)));
        return r::Vector2{myHandLayout(count).left, VirtualH - CardHeight - MyCardBorderMarginY};
    }
    const auto isRight = playerId == seats.right;
    const auto isLeft = playerId == seats.left;
    if (not isLeft and not isRight) { return std::nullopt; }
    const auto cardCount = std::max(1, isRight ? ctx().rightCardCount : ctx().leftCardCount);
    const auto totalHeight
        = (static_cast<float>(cardCount) - 1.f) * handCardGapY(static_cast<std::size_t>(cardCount)) + CardHeight;
    const auto x = isRight ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    const auto y = (VirtualH - totalHeight) * 0.5f;
    return r::Vector2{x, y};
}

[[nodiscard]] auto hiddenHandTopmostCardPosition(const PlayerId& playerId, const int cardCount)
    -> std::optional<r::Vector2>
{
    if (std::empty(playerId) or not ctx().canStartGame() or cardCount <= 0) { return std::nullopt; }
    const auto seats = getTableSeats();
    if (playerId == seats.bottom) {
        const auto [left, gapX] = myHandLayout(static_cast<std::size_t>(cardCount));
        return r::Vector2{left + static_cast<float>(cardCount - 1) * gapX, VirtualH - CardHeight - MyCardBorderMarginY};
    }
    const auto isRight = playerId == seats.right;
    const auto isLeft = playerId == seats.left;
    if (not isLeft and not isRight) { return std::nullopt; }
    const auto tricksTaken = ctx().player(playerId).tricksTaken;
    const auto cardGapY = sideHandGapY(cardCount, tricksTaken);
    const auto totalHeight = (static_cast<float>(cardCount) - 1.f) * cardGapY + CardHeight;
    const auto x = isRight ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    const auto y = (VirtualH - totalHeight) * 0.5f + static_cast<float>(cardCount - 1) * cardGapY;
    return r::Vector2{x, y};
}

[[nodiscard]] auto isCardMoving(const PlayerId& playerId) -> bool
{ return rng::any_of(ctx().movingCards, equalTo(playerId), &MovingCard::playerId); }

[[nodiscard]] auto isTalonTransferAnimating() -> bool
{ return not std::empty(ctx().talonTransfers); }

auto startCardMove(
    const PlayerId& playerId,
    const Card& card,
    std::optional<r::Vector2> fromHint = {},
    const bool revealFromBack = false,
    const bool playSoundOnArrival = false) -> void
{
    const auto to = playedCardPosition(playerId);
    if (not to) { return; }
    const auto from = fromHint.value_or(handAnchor(playerId).value_or(*to));
    const auto durationMs = cardMotionDurationMs(from, *to);
    std::erase_if(ctx().movingCards, [&](const MovingCard& movingCard) { return movingCard.playerId == playerId; });
    ctx().movingCards.push_back(
        MovingCard{playerId, &card, from, *to, emscripten_get_now(), durationMs, revealFromBack, playSoundOnArrival});
}

auto drawCardFace(const Card& card, const r::Rectangle& dest, const Color tint = WHITE) -> void
{
    if (dest.width <= 0.f or dest.height <= 0.f) { return; }
    const auto& texture = card.faceTexture();
    drawScaledTexture(texture, dest, tint); // on whole pixels, or filtered as it turns over
}

auto drawCardShineEffect(const Card& card, const r::Vector2& cardPosition, const r::Color tint, const float elapsed)
    -> void
{
    auto& cardShineShader = ctx().cardShineShader;
    const auto& texture = card.faceTexture();
    if (not cardShineShader.isLoaded) {
        drawFace(texture, cardPosition, tint);
        return;
    }
    const auto loopedElapsed = std::fmod(elapsed, 1000.0f);
    const auto cardSize = std::array{CardWidth, CardHeight};
    SetShaderValue(cardShineShader.shader, cardShineShader.timeLoc, &loopedElapsed, SHADER_UNIFORM_FLOAT);
    SetShaderValue(cardShineShader.shader, cardShineShader.cardSizeLoc, cardSize.data(), SHADER_UNIFORM_VEC2);
    BeginShaderMode(cardShineShader.shader);
    drawFace(texture, cardPosition, tint);
    EndShaderMode();
}

auto drawBackCard(const r::Rectangle& card) -> void
{
    if (card.width <= 0.f or card.height <= 0.f) { return; }
    const auto shortSide = std::min(card.width, card.height);
    const auto radius = shortSide * 0.1f;
    const auto outline = smooth::roundedRectanglePoints(card, radius);
    smooth::fillConvexPolygon(outline, getGuiColor(BASE_COLOR_NORMAL));

    // Clip the existing diagonal to the rounded silhouette instead of hiding its square corners with a thick border.
    const auto sideOfDiagonal = [&](const Vector2 point) {
        return (point.x - card.x) * card.height + (point.y - card.y - card.height) * card.width;
    };
    auto accent = std::vector<Vector2>{};
    accent.reserve(outline.size());
    auto from = outline.back();
    auto fromSide = sideOfDiagonal(from);
    for (const auto to : outline) {
        const auto toSide = sideOfDiagonal(to);
        if ((fromSide < 0.f and toSide > 0.f) or (fromSide > 0.f and toSide < 0.f)) {
            accent.push_back(Vector2Lerp(from, to, fromSide / (fromSide - toSide)));
        }
        if (toSide >= 0.f) { accent.push_back(to); }
        from = to;
        fromSide = toSide;
    }
    smooth::fillConvexPolygon(accent, getGuiColor(BASE_COLOR_DISABLED));
    strokeInsetRoundedRectangle(card, radius, shortSide / 70.f, getGuiColor(BORDER_COLOR_NORMAL));
}

auto drawMovingCards() -> void
{
    if (std::empty(ctx().movingCards)) { return; }
    const auto now = emscripten_get_now();
    std::erase_if(ctx().movingCards, [&](MovingCard& movingCard) {
        const auto progress = std::clamp((now - movingCard.startedAt) / movingCard.durationMs, 0.0, 1.0);
        const auto motionProgress = easeOutCubic(static_cast<float>(progress));
        if (movingCard.playSoundOnArrival && motionProgress >= 0.75f) {
            playSound(ctx().sound.placeCard); // on other player's card
            movingCard.playSoundOnArrival = false;
        }
        const auto pos = Vector2Lerp(movingCard.from, movingCard.to, motionProgress);
        if (movingCard.revealFromBack) {
            const auto flipProgress = static_cast<float>(progress);
            const auto visibleWidth = CardWidth * std::abs(std::cos(std::numbers::pi_v<float> * flipProgress));
            const auto dest = r::Rectangle{
                pos.x + (CardWidth - visibleWidth) * 0.5f, pos.y, std::max(visibleWidth, 0.5f), CardHeight};
            if (flipProgress < 0.5f) {
                drawBackCard(dest);
            } else {
                drawCardFace(*movingCard.card, dest);
            }
        } else {
            drawFace(movingCard.card->faceTexture(), pos);
        }
        return progress >= 1.0;
    });
}

auto startHandRevealAnimation(const PlayerId& playerId) -> void
{
    const auto durationMs = cardMotionDurationMs(static_cast<double>(CardWidth));
    ctx().handRevealAnimations.insert_or_assign(playerId, HandRevealAnimation{emscripten_get_now(), durationMs});
}

[[nodiscard]] auto handRevealProgress(const PlayerId& playerId) -> std::optional<float>
{
    const auto it = ctx().handRevealAnimations.find(playerId);
    if (it == ctx().handRevealAnimations.end()) { return std::nullopt; }
    const auto progress = static_cast<float>(
        std::clamp((emscripten_get_now() - it->second.startedAt) / it->second.durationMs, 0.0, 1.0));
    if (progress >= 1.0f) {
        ctx().handRevealAnimations.erase(it);
        return std::nullopt;
    }
    return progress;
}

auto drawRevealingHand(
    const r::Vector2& pos, Player& player, const float cardGap, const float progress, const bool horizontal = false)
    -> void
{
    for (auto&& [i, card] : player.hand | rv::enumerate) {
        const auto visibleWidth = CardWidth * std::abs(std::cos(std::numbers::pi_v<float> * progress));
        const auto cardPos = horizontal ? r::Vector2{pos.x + static_cast<float>(i) * cardGap, pos.y}
                                        : r::Vector2{pos.x, pos.y + static_cast<float>(i) * cardGap};
        const auto dest = r::Rectangle{
            cardPos.x + (CardWidth - std::max(visibleWidth, 0.5f)) * 0.5f,
            cardPos.y,
            std::max(visibleWidth, 0.5f),
            CardHeight};
        if (progress < 0.5f) {
            drawBackCard(dest);
        } else {
            drawCardFace(*card, dest);
        }
    }
}

[[nodiscard]] auto isPassGameTalonAnimating() -> bool
{
    return ctx().passGameTalon.exists()
        and (ctx().visiblePassGameTalonCard != ctx().passGameTalon.get().name or not ctx().visiblePassGameTalonLanded);
}

auto drawPassGameTalon() -> void
{
    if (not ctx().passGameTalon.exists()) { return; }
    const auto& card = ctx().passGameTalon.get();
    const auto now = ctx().window.GetTime();
    if (ctx().visiblePassGameTalonCard != card.name) {
        ctx().visiblePassGameTalonCard = card.name;
        ctx().visiblePassGameTalonStartedAt = now;
    }
    const auto topSlot = playSlots().top;
    const auto from = r::Vector2{topSlot.x, -CardHeight * 1.3f};
    const auto appearDuration = cardMotionDurationMs(from, topSlot) / 1000.0;
    const auto progress
        = std::clamp(static_cast<float>((now - ctx().visiblePassGameTalonStartedAt) / appearDuration), 0.0f, 1.0f);
    const auto easedProgress = easeOutCubic(progress);
    const auto pos = Vector2Lerp(from, topSlot, easedProgress);
    drawFace(card.faceTexture(), pos);
    ctx().visiblePassGameTalonLanded = progress >= 1.0f;
}

[[nodiscard]] auto pendingTalonRevealPositions() -> std::vector<r::Vector2>
{
    static constexpr auto gap = CardWidth / 5.f;
    const auto count = static_cast<float>(std::size(ctx().pendingTalonReveal));
    const auto totalWidth = CardWidth * count + gap * std::max(0.f, count - 1.f);
    const auto x = (VirtualW - totalWidth) * 0.5f;
    const auto y = (VirtualH - CardHeight) * 0.5f;
    auto positions = std::vector<r::Vector2>{};
    positions.reserve(std::size(ctx().pendingTalonReveal));
    for (const auto [i, _] : ctx().pendingTalonReveal | rv::enumerate) {
        positions.push_back({x + static_cast<float>(i) * (CardWidth + gap), y});
    }
    return positions;
}

[[nodiscard]] auto myHandCardPositions(const std::list<const Card*>& hand) -> std::map<CardNameView, r::Vector2>
{
    const auto [left, gapX] = myHandLayout(std::size(hand));
    const auto y = VirtualH - CardHeight - MyCardBorderMarginY;
    auto positions = std::map<CardNameView, r::Vector2>{};
    for (auto&& [i, card] : hand | rv::enumerate) {
        positions.emplace(card->name, r::Vector2{left + static_cast<float>(i) * gapX, y});
    }
    return positions;
}

[[nodiscard]] auto visibleOpponentHandCardPositions(const PlayerId& playerId, const std::list<const Card*>& hand)
    -> std::map<CardNameView, r::Vector2>
{
    const auto seats = getTableSeats();
    if (playerId == seats.bottom) { return myHandCardPositions(hand); }
    const auto isRightSide = playerId == seats.right;
    if (!isRightSide && playerId != seats.left) { return {}; }
    const auto cardCount = std::ssize(hand);
    const auto cardGapY = sideHandGapY(cardCount, ctx().player(playerId).tricksTaken);
    const auto totalHeight = (static_cast<float>(cardCount) - 1.f) * cardGapY + CardHeight;
    const auto x = isRightSide ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    const auto y = (VirtualH - totalHeight) * 0.5f;
    auto positions = std::map<CardNameView, r::Vector2>{};
    for (auto&& [i, card] : hand | rv::enumerate) {
        positions.emplace(card->name, r::Vector2{x, y + static_cast<float>(i) * cardGapY});
    }
    return positions;
}

[[nodiscard]] auto visibleHandCardPositions(const PlayerId& playerId, const std::list<const Card*>& hand)
    -> std::map<CardNameView, r::Vector2>
{ return playerId == ctx().myPlayerId ? myHandCardPositions(hand) : visibleOpponentHandCardPositions(playerId, hand); }

[[nodiscard]] auto hiddenHandLayoutPositions(const PlayerId& playerId, const int cardCount) -> std::vector<r::Vector2>;

[[nodiscard]] auto initialDealDeckPosition() -> r::Vector2
{ return {VirtualW * 0.5f - CardWidth * 0.5f, -CardHeight * 1.15f}; }

[[nodiscard]] auto initialDealOrder() -> std::vector<PlayerId>
{
    if (!ctx().canStartGame()) { return {}; }
    auto order = tableSeatOrder();
    if (!std::empty(ctx().forehandId)) {
        if (const auto it = rng::find(order, ctx().forehandId); it != order.end()) { rng::rotate(order, it); }
    }
    if (const auto dealer = dealerId()) { std::erase(order, *dealer); }
    return order;
}

auto startInitialDealAnimations() -> void
{
    if (!ctx().canStartGame()) { return; }
    const auto order = initialDealOrder();
    if (std::empty(order)) { return; }
    static constexpr auto initialDealSpeedMultiplier = 0.4;
    const auto seats = getTableSeats();
    auto targetsByPlayer = std::map<PlayerId, std::vector<InitialDealCardAnimation>>{};
    const auto deck = initialDealDeckPosition();
    const auto dealDurationMs
        = [&](const r::Vector2& to) { return cardMotionDurationMs(deck, to) * initialDealSpeedMultiplier; };
    if (not isDealer(ctx().myPlayerId)) {
        const auto myPositions = myHandCardPositions(ctx().myPlayer().hand);
        for (const auto* card : ctx().myPlayer().hand) {
            targetsByPlayer[ctx().myPlayerId].push_back(
                InitialDealCardAnimation{
                    card, deck, myPositions.at(card->name), 0.0, dealDurationMs(myPositions.at(card->name)), false});
        }
    }
    auto opponentIds = std::vector<PlayerId>{seats.left, seats.right};
    if (seats.bottom != ctx().myPlayerId) { opponentIds.push_back(seats.bottom); }
    for (const auto& playerId : opponentIds) {
        auto& player = ctx().player(playerId);
        if (!std::empty(player.hand)) {
            const auto positions = visibleOpponentHandCardPositions(playerId, player.hand);
            for (const auto* card : player.hand) {
                const auto pos = positions.at(card->name);
                targetsByPlayer[playerId].push_back(
                    InitialDealCardAnimation{card, deck, pos, 0.0, dealDurationMs(pos), false});
            }
            continue;
        }
        const auto count = opponentCardCount(playerId);
        const auto positions = hiddenHandLayoutPositions(playerId, count);
        for (const auto& pos : positions) {
            targetsByPlayer[playerId].push_back(
                InitialDealCardAnimation{nullptr, deck, pos, 0.0, dealDurationMs(pos), true});
        }
    }

    static constexpr auto dealStaggerMs = 22.0;
    auto dealIndex = 0;
    for (auto round = 0;; ++round) {
        auto dealtAny = false;
        for (const auto& playerId : order) {
            auto& cards = targetsByPlayer[playerId];
            const auto index = static_cast<std::size_t>(round);
            if (index >= cards.size()) { continue; }
            cards[index].delayMs = static_cast<double>(dealIndex) * dealStaggerMs;
            ++dealIndex;
            dealtAny = true;
        }
        if (!dealtAny) { break; }
    }

    const auto startedAt = emscripten_get_now();
    ctx().initialDealAnimations.clear();
    for (auto& [playerId, cards] : targetsByPlayer) {
        ctx().initialDealAnimations.insert_or_assign(playerId, InitialDealAnimation{std::move(cards), startedAt});
    }
}

auto drawInitialDealAnimation(const PlayerId& playerId) -> void
{
    const auto it = ctx().initialDealAnimations.find(playerId);
    if (it == ctx().initialDealAnimations.end()) { return; }
    const auto now = emscripten_get_now();
    auto isFinished = true;
    for (const auto& dealt : it->second.cards) {
        const auto elapsed = now - it->second.startedAt - dealt.delayMs;
        if (elapsed < 0.0) {
            isFinished = false;
            continue;
        }
        const auto progress = std::clamp(elapsed / dealt.durationMs, 0.0, 1.0);
        const auto pos = Vector2Lerp(dealt.from, dealt.to, easeOutCubic(static_cast<float>(progress)));
        if (dealt.drawBackOnly) {
            drawBackCard({pos.x, pos.y, CardWidth, CardHeight});
        } else if (dealt.card != nullptr) {
            ctx().cardPositions[dealt.card->name] = pos;
            drawFace(dealt.card->faceTexture(), pos);
        }
        if (progress < 1.0) { isFinished = false; }
    }
    if (isFinished) { ctx().initialDealAnimations.erase(it); }
}

[[nodiscard]] auto isInitialDealAnimating() -> bool
{ return !ctx().initialDealAnimations.empty(); }

[[nodiscard]] auto hiddenHandLayoutPositions(const PlayerId& playerId, const int cardCount) -> std::vector<r::Vector2>
{
    const auto seats = getTableSeats();
    if (playerId == seats.bottom) {
        const auto [left, gapX] = myHandLayout(static_cast<std::size_t>(std::max(cardCount, 1)));
        const auto y = VirtualH - CardHeight - MyCardBorderMarginY;
        auto positions = std::vector<r::Vector2>{};
        positions.reserve(static_cast<std::size_t>(std::max(cardCount, 0)));
        for (auto i = 0; i < cardCount; ++i) { positions.push_back({left + static_cast<float>(i) * gapX, y}); }
        return positions;
    }
    const auto isRightSide = playerId == seats.right;
    const auto tricksTaken = ctx().player(playerId).tricksTaken;
    const auto cardGapY = sideHandGapY(cardCount, tricksTaken);
    const auto totalHeight = (static_cast<float>(cardCount) - 1.f) * cardGapY + CardHeight;
    const auto x = isRightSide ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    const auto y = (VirtualH - totalHeight) * 0.5f;
    auto positions = std::vector<r::Vector2>{};
    positions.reserve(static_cast<std::size_t>(cardCount));
    for (auto i = 0; i < cardCount; ++i) { positions.push_back({x, y + static_cast<float>(i) * cardGapY}); }
    return positions;
}

auto startHiddenHandReflowAnimation(
    const PlayerId& playerId, const int currentCardCount, const int futureCardCount, const double durationMs) -> void
{
    auto animation = HiddenHandReflowAnimation{};
    animation.startedAt = emscripten_get_now();
    animation.durationMs = durationMs;
    animation.currentCardCount = currentCardCount;
    animation.futureCardCount = std::max(futureCardCount, 0);
    const auto fromPositions = hiddenHandLayoutPositions(playerId, currentCardCount);
    const auto toPositions = hiddenHandLayoutPositions(playerId, animation.futureCardCount);
    const auto remainingCardCount = std::min(currentCardCount, animation.futureCardCount);
    animation.positions.reserve(static_cast<std::size_t>(remainingCardCount));
    for (auto i = 0; i < remainingCardCount; ++i) {
        const auto index = static_cast<std::size_t>(i);
        animation.positions.emplace_back(fromPositions.at(index), toPositions.at(index));
    }
    ctx().hiddenHandReflowAnimations.insert_or_assign(playerId, std::move(animation));
}

[[nodiscard]] auto hiddenHandReflowProgress(const PlayerId& playerId) -> std::optional<float>
{
    const auto it = ctx().hiddenHandReflowAnimations.find(playerId);
    if (it == ctx().hiddenHandReflowAnimations.end()) { return std::nullopt; }
    const auto progress = static_cast<float>(
        std::clamp((emscripten_get_now() - it->second.startedAt) / it->second.durationMs, 0.0, 1.0));
    const auto currentCardCount
        = playerId == ctx().myPlayerId ? std::ssize(ctx().player(playerId).hand) : opponentCardCount(playerId);
    if (progress >= 1.0f && currentCardCount == it->second.futureCardCount) {
        ctx().hiddenHandReflowAnimations.erase(it);
        return std::nullopt;
    }
    return progress;
}

[[nodiscard]] auto hiddenHandVisualCardCount(const PlayerId& playerId, const int fallbackCount) -> int
{
    const auto it = ctx().hiddenHandReflowAnimations.find(playerId);
    return it == ctx().hiddenHandReflowAnimations.end() ? fallbackCount : it->second.futureCardCount;
}

auto drawAnimatedHiddenHand(const PlayerId& playerId, const float progress) -> void
{
    const auto it = ctx().hiddenHandReflowAnimations.find(playerId);
    if (it == ctx().hiddenHandReflowAnimations.end()) { return; }
    const auto easedProgress = easeInOutCubic(progress);
    for (const auto& [from, to] : it->second.positions) {
        const auto pos = Vector2Lerp(from, to, easedProgress);
        drawBackCard({pos.x, pos.y, CardWidth, CardHeight});
    }
}

auto startMyHandReflowAnimation(const std::list<const Card*>& futureHand, const double durationMs) -> void
{
    auto animation = HandReflowAnimation{};
    animation.startedAt = emscripten_get_now();
    animation.durationMs = durationMs;
    animation.currentCardCount = std::ssize(ctx().myPlayer().hand);
    animation.futureCardCount = std::ssize(futureHand);
    const auto currentPositions = myHandCardPositions(ctx().myPlayer().hand);
    const auto futurePositions = myHandCardPositions(futureHand);
    for (const auto& card : ctx().myPlayer().hand) {
        const auto fromIt = currentPositions.find(card->name);
        const auto toIt = futurePositions.find(card->name);
        if (fromIt == currentPositions.end() || toIt == futurePositions.end()) { continue; }
        animation.positions.insert_or_assign(card->name, std::pair{fromIt->second, toIt->second});
    }
    ctx().myHandReflowAnimation = std::move(animation);
}

auto startMyHandReflowAnimation(
    const std::list<const Card*>& currentHand, const std::list<const Card*>& futureHand, const double durationMs)
    -> void
{
    auto animation = HandReflowAnimation{};
    animation.startedAt = emscripten_get_now();
    animation.durationMs = durationMs;
    animation.currentCardCount = std::ssize(currentHand);
    animation.futureCardCount = std::ssize(futureHand);
    const auto currentPositions = myHandCardPositions(currentHand);
    const auto futurePositions = myHandCardPositions(futureHand);
    for (const auto& card : currentHand) {
        const auto fromIt = currentPositions.find(card->name);
        const auto toIt = futurePositions.find(card->name);
        if (fromIt == currentPositions.end() || toIt == futurePositions.end()) { continue; }
        animation.positions.insert_or_assign(card->name, std::pair{fromIt->second, toIt->second});
    }
    ctx().myHandReflowAnimation = std::move(animation);
}

auto startVisibleHandReflowAnimation(
    const PlayerId& playerId,
    const std::list<const Card*>& currentHand,
    const std::list<const Card*>& futureHand,
    const double durationMs) -> void
{
    if (playerId == ctx().myPlayerId) {
        startMyHandReflowAnimation(futureHand, durationMs);
        return;
    }
    auto animation = HandReflowAnimation{};
    animation.startedAt = emscripten_get_now();
    animation.durationMs = durationMs;
    animation.currentCardCount = std::ssize(currentHand);
    animation.futureCardCount = std::ssize(futureHand);
    const auto currentPositions = visibleHandCardPositions(playerId, currentHand);
    const auto futurePositions = visibleHandCardPositions(playerId, futureHand);
    for (const auto& card : currentHand) {
        const auto fromIt = currentPositions.find(card->name);
        const auto toIt = futurePositions.find(card->name);
        if (fromIt == currentPositions.end() || toIt == futurePositions.end()) { continue; }
        animation.positions.insert_or_assign(card->name, std::pair{fromIt->second, toIt->second});
    }
    ctx().visibleHandReflowAnimations.insert_or_assign(playerId, std::move(animation));
}

[[nodiscard]] auto myHandReflowProgress() -> std::optional<float>
{
    if (!ctx().myHandReflowAnimation.has_value()) { return std::nullopt; }
    const auto& animation = *ctx().myHandReflowAnimation;
    const auto progress
        = static_cast<float>(std::clamp((emscripten_get_now() - animation.startedAt) / animation.durationMs, 0.0, 1.0));
    if (progress >= 1.0f
        && ctx().talonTransfers.empty()
        && std::ssize(ctx().myPlayer().hand) == animation.futureCardCount) {
        ctx().myHandReflowAnimation.reset();
        return std::nullopt;
    }
    if (progress >= 1.0f) { return 1.0f; }
    return progress;
}

[[nodiscard]] auto myHandDiscardProgress() -> std::optional<float>;

[[nodiscard]] auto visibleHandReflowProgress(const PlayerId& playerId) -> std::optional<float>
{
    const auto it = ctx().visibleHandReflowAnimations.find(playerId);
    if (it == ctx().visibleHandReflowAnimations.end()) { return std::nullopt; }
    const auto progress = static_cast<float>(
        std::clamp((emscripten_get_now() - it->second.startedAt) / it->second.durationMs, 0.0, 1.0));
    if (progress >= 1.0f && std::ssize(ctx().player(playerId).hand) == it->second.futureCardCount) {
        ctx().visibleHandReflowAnimations.erase(it);
        return std::nullopt;
    }
    if (progress >= 1.0f) { return 1.0f; }
    return progress;
}

[[nodiscard]] auto visibleHandVisualCardCount(const PlayerId& playerId, const int fallbackCount) -> int
{
    const auto it = ctx().visibleHandReflowAnimations.find(playerId);
    return it == ctx().visibleHandReflowAnimations.end() ? fallbackCount : it->second.futureCardCount;
}

[[nodiscard]] auto myHandLayoutMetricsForCount(const int cardCount) -> HandLayoutMetrics
{
    const auto safeCardCount = std::max(cardCount, 1);
    const auto [left, gapX] = myHandLayout(static_cast<std::size_t>(safeCardCount));
    const auto totalWidth = (static_cast<float>(safeCardCount) - 1.f) * gapX + CardWidth;
    return {{left, VirtualH - CardHeight - MyCardBorderMarginY}, totalWidth};
}

[[nodiscard]] auto currentMyHandLayoutMetrics() -> HandLayoutMetrics
{
    if (const auto progress = myHandDiscardProgress();
        progress.has_value() && ctx().myHandDiscardAnimation.has_value()) {
        const auto easedProgress = easeInOutCubic(*progress);
        const auto from = myHandLayoutMetricsForCount(ctx().myHandDiscardAnimation->currentCardCount);
        const auto to = myHandLayoutMetricsForCount(ctx().myHandDiscardAnimation->futureCardCount);
        return {
            Vector2Lerp(from.firstLeftTopPos, to.firstLeftTopPos, easedProgress),
            std::lerp(from.totalSpan, to.totalSpan, easedProgress)};
    }
    if (const auto progress = myHandReflowProgress(); progress.has_value() && ctx().myHandReflowAnimation.has_value()) {
        const auto easedProgress = easeInOutCubic(*progress);
        const auto from = myHandLayoutMetricsForCount(ctx().myHandReflowAnimation->currentCardCount);
        const auto to = myHandLayoutMetricsForCount(ctx().myHandReflowAnimation->futureCardCount);
        return {
            Vector2Lerp(from.firstLeftTopPos, to.firstLeftTopPos, easedProgress),
            std::lerp(from.totalSpan, to.totalSpan, easedProgress)};
    }
    return myHandLayoutMetricsForCount(std::ssize(ctx().myPlayer().hand));
}

[[nodiscard]] auto sideHandLayoutMetricsForCount(const PlayerId& playerId, const int cardCount) -> HandLayoutMetrics
{
    const auto seats = getTableSeats();
    const auto safeCardCount = std::max(cardCount, 1);
    if (playerId == seats.bottom) { return myHandLayoutMetricsForCount(safeCardCount); }
    const auto totalHeight
        = (static_cast<float>(safeCardCount) - 1.f) * sideHandGapY(safeCardCount, ctx().player(playerId).tricksTaken)
        + CardHeight;
    const auto x = playerId == seats.right ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    return {{x, (VirtualH - totalHeight) * 0.5f}, totalHeight};
}

[[nodiscard]] auto currentSideHandLayoutMetrics(const PlayerId& playerId, const int fallbackCount) -> HandLayoutMetrics
{
    if (const auto progress = visibleHandReflowProgress(playerId); progress.has_value()) {
        const auto it = ctx().visibleHandReflowAnimations.find(playerId);
        if (it != ctx().visibleHandReflowAnimations.end()) {
            const auto easedProgress = easeInOutCubic(*progress);
            const auto from = sideHandLayoutMetricsForCount(playerId, it->second.currentCardCount);
            const auto to = sideHandLayoutMetricsForCount(playerId, it->second.futureCardCount);
            return {
                Vector2Lerp(from.firstLeftTopPos, to.firstLeftTopPos, easedProgress),
                std::lerp(from.totalSpan, to.totalSpan, easedProgress)};
        }
    }
    if (const auto progress = hiddenHandReflowProgress(playerId); progress.has_value()) {
        const auto it = ctx().hiddenHandReflowAnimations.find(playerId);
        if (it != ctx().hiddenHandReflowAnimations.end()) {
            const auto easedProgress = easeInOutCubic(*progress);
            const auto from = sideHandLayoutMetricsForCount(playerId, it->second.currentCardCount);
            const auto to = sideHandLayoutMetricsForCount(playerId, it->second.futureCardCount);
            return {
                Vector2Lerp(from.firstLeftTopPos, to.firstLeftTopPos, easedProgress),
                std::lerp(from.totalSpan, to.totalSpan, easedProgress)};
        }
    }
    return sideHandLayoutMetricsForCount(playerId, fallbackCount);
}

[[nodiscard]] auto animatedMyHandCardPositions(const float progress) -> std::map<CardNameView, r::Vector2>
{
    auto positions = std::map<CardNameView, r::Vector2>{};
    if (!ctx().myHandReflowAnimation.has_value()) { return positions; }
    const auto easedProgress = easeInOutCubic(progress);
    for (const auto* card : ctx().myPlayer().hand) {
        const auto it = ctx().myHandReflowAnimation->positions.find(card->name);
        if (it == ctx().myHandReflowAnimation->positions.end()) { continue; }
        const auto [from, to] = it->second;
        const auto pos = Vector2Lerp(from, to, easedProgress);
        positions.insert_or_assign(card->name, pos);
    }
    return positions;
}

[[nodiscard]] auto animatedVisibleHandCardPositions(const PlayerId& playerId, const float progress)
    -> std::map<CardNameView, r::Vector2>
{
    auto positions = std::map<CardNameView, r::Vector2>{};
    const auto it = ctx().visibleHandReflowAnimations.find(playerId);
    if (it == ctx().visibleHandReflowAnimations.end()) { return positions; }
    const auto easedProgress = easeInOutCubic(progress);
    for (const auto* card : ctx().player(playerId).hand) {
        const auto posIt = it->second.positions.find(card->name);
        if (posIt == it->second.positions.end()) { continue; }
        const auto [from, to] = posIt->second;
        positions.insert_or_assign(card->name, Vector2Lerp(from, to, easedProgress));
    }
    return positions;
}

[[nodiscard]] auto talonTransferDrawPosition(const TalonTransferCard& transfer) -> r::Vector2
{
    const auto progress = std::clamp((emscripten_get_now() - transfer.startedAt) / transfer.durationMs, 0.0, 1.0);
    const auto motionProgress = easeInOutCubic(static_cast<float>(progress));
    const auto center = Vector2Lerp(transfer.groupFromCenter, transfer.groupToCenter, motionProgress);
    const auto fromOffset = Vector2Subtract(transfer.from, transfer.groupFromCenter);
    const auto toOffset = Vector2Subtract(transfer.to, transfer.groupToCenter);
    const auto offset = Vector2Lerp(fromOffset, toOffset, motionProgress);
    return Vector2Add(center, offset);
}

auto drawAnimatedMyHandCards(Player& player, const float progress) -> void
{
    const auto positions = animatedMyHandCardPositions(progress);
    if (positions.empty()) { return; }
    const auto drawTalonTransfersInHand = ctx().talonTransferPlayerId == ctx().myPlayerId
        && !ctx().talonTransfers.empty()
        && !ctx().talonTransferCards.empty();
    if (!drawTalonTransfersInHand) {
        for (const auto* card : player.hand) {
            const auto it = positions.find(card->name);
            if (it == positions.end()) { continue; }
            ctx().cardPositions[card->name] = it->second;
            drawFace(card->faceTexture(), it->second);
        }
        return;
    }

    auto futureHand = player.hand;
    for (const auto cardName : ctx().talonTransferCards) { futureHand.emplace_back(&getCard(cardName)); }
    futureHand.sort(cardLess(&Card::name));

    auto transferPositions = std::map<CardNameView, r::Vector2>{};
    for (const auto& transfer : ctx().talonTransfers) {
        transferPositions.insert_or_assign(transfer.card->name, talonTransferDrawPosition(transfer));
    }

    for (const auto* card : futureHand) {
        if (const auto transferIt = transferPositions.find(card->name); transferIt != transferPositions.end()) {
            drawFace(card->faceTexture(), transferIt->second);
            continue;
        }
        const auto it = positions.find(card->name);
        if (it == positions.end()) { continue; }
        ctx().cardPositions[card->name] = it->second;
        drawFace(card->faceTexture(), it->second);
    }
}

auto drawAnimatedVisibleHandCards(Player& player, const float progress) -> void
{
    const auto positions = animatedVisibleHandCardPositions(player.id, progress);
    if (positions.empty()) { return; }
    for (const auto* card : player.hand) {
        const auto it = positions.find(card->name);
        if (it == positions.end()) { continue; }
        ctx().cardPositions[card->name] = it->second;
        drawFace(card->faceTexture(), it->second);
    }
}

auto startMyHandDiscardAnimation(
    const std::list<const Card*>& currentHand, const std::list<const Card*>& futureHand, const double durationMs)
    -> void
{
    auto animation = MyHandDiscardAnimation{};
    animation.startedAt = emscripten_get_now();
    animation.durationMs = durationMs;
    animation.currentCardCount = std::ssize(currentHand);
    animation.futureCardCount = std::ssize(futureHand);
    const auto currentPositions = myHandCardPositions(currentHand);
    const auto futurePositions = myHandCardPositions(futureHand);
    for (const auto* card : currentHand) {
        animation.drawOrder.push_back(card->name);
        if (const auto toIt = futurePositions.find(card->name); toIt != futurePositions.end()) {
            animation.remainingPositions.insert_or_assign(
                card->name, std::pair{currentPositions.at(card->name), toIt->second});
        }
    }
    ctx().myHandDiscardAnimation = std::move(animation);
}

[[nodiscard]] auto myHandDiscardProgress() -> std::optional<float>
{
    if (!ctx().myHandDiscardAnimation.has_value()) { return std::nullopt; }
    const auto& animation = *ctx().myHandDiscardAnimation;
    const auto progress
        = static_cast<float>(std::clamp((emscripten_get_now() - animation.startedAt) / animation.durationMs, 0.0, 1.0));
    if (progress >= 1.0f) { return 1.0f; }
    return progress;
}

[[nodiscard]] auto talonDiscardDrawPosition(const TalonDiscardCard& discard) -> r::Vector2
{
    const auto progress = std::clamp((emscripten_get_now() - discard.startedAt) / discard.durationMs, 0.0, 1.0);
    const auto motionProgress = easeInCubic(static_cast<float>(progress));
    const auto center = Vector2Lerp(discard.groupFromCenter, discard.groupToCenter, motionProgress);
    const auto fromOffset = Vector2Subtract(discard.from, discard.groupFromCenter);
    const auto toOffset = Vector2Subtract(discard.to, discard.groupToCenter);
    const auto offset = Vector2Lerp(fromOffset, toOffset, motionProgress);
    return Vector2Add(center, offset);
}

auto drawAnimatedMyDiscardHand([[maybe_unused]] Player& player, const float progress) -> void
{
    if (!ctx().myHandDiscardAnimation.has_value()) { return; }
    const auto easedProgress = easeInOutCubic(progress);
    auto remainingPositions = std::map<CardNameView, r::Vector2>{};
    for (const auto& [name, endpoints] : ctx().myHandDiscardAnimation->remainingPositions) {
        const auto [from, to] = endpoints;
        remainingPositions.insert_or_assign(name, Vector2Lerp(from, to, easedProgress));
    }
    auto discardPositions = std::map<CardNameView, r::Vector2>{};
    for (const auto& discard : ctx().talonDiscards) {
        if (discard.card == nullptr || discard.drawBackOnly) { continue; }
        discardPositions.insert_or_assign(discard.card->name, talonDiscardDrawPosition(discard));
    }
    for (const auto cardName : ctx().myHandDiscardAnimation->drawOrder) {
        if (const auto discardIt = discardPositions.find(cardName); discardIt != discardPositions.end()) {
            drawFace(getCard(cardName).faceTexture(), discardIt->second);
            continue;
        }
        if (const auto remainingIt = remainingPositions.find(cardName); remainingIt != remainingPositions.end()) {
            ctx().cardPositions[cardName] = remainingIt->second;
            drawFace(getCard(cardName).faceTexture(), remainingIt->second);
        }
    }
}

[[nodiscard]] auto hiddenHandTargetPositions(const PlayerId& playerId, const int addedCardCount)
    -> std::vector<r::Vector2>
{
    const auto seats = getTableSeats();
    auto& player = ctx().player(playerId);
    const auto baseCardCount = not std::empty(player.hand) ? std::ssize(player.hand) : opponentCardCount(playerId);
    const auto finalCardCount = baseCardCount + addedCardCount;
    if (playerId == seats.bottom) {
        const auto [left, gapX] = myHandLayout(static_cast<std::size_t>(std::max<std::ptrdiff_t>(finalCardCount, 1)));
        const auto y = VirtualH - CardHeight - MyCardBorderMarginY;
        auto positions = std::vector<r::Vector2>{};
        positions.reserve(static_cast<std::size_t>(addedCardCount));
        for (auto i = finalCardCount - addedCardCount; i < finalCardCount; ++i) {
            positions.push_back({left + static_cast<float>(i) * gapX, y});
        }
        return positions;
    }
    const auto gapY = sideHandGapY(finalCardCount, player.tricksTaken);
    const auto totalHeight = (static_cast<float>(finalCardCount) - 1.f) * gapY + CardHeight;
    const auto x = playerId == seats.right ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    const auto y = (VirtualH - totalHeight) * 0.5f;
    auto positions = std::vector<r::Vector2>{};
    positions.reserve(static_cast<std::size_t>(addedCardCount));
    for (auto i = finalCardCount - addedCardCount; i < finalCardCount; ++i) {
        positions.push_back({x, y + static_cast<float>(i) * gapY});
    }
    return positions;
}

[[nodiscard]] auto talonDiscardTargetPosition(const PlayerId& playerId) -> r::Vector2
{
    const auto seats = getTableSeats();
    if (playerId == seats.bottom) { return {VirtualW * 0.5f - CardWidth * 0.5f, VirtualH + CardHeight * 0.2f}; }
    if (playerId == seats.right) { return {VirtualW + CardWidth * 0.2f, VirtualH * 0.5f - CardHeight * 0.5f}; }
    if (playerId == seats.left) { return {-CardWidth * 1.2f, VirtualH * 0.5f - CardHeight * 0.5f}; }
    return {VirtualW * 0.5f - CardWidth * 0.5f, VirtualH + CardHeight * 0.2f};
}

[[nodiscard]] auto hiddenHandDiscardStartPositions(const PlayerId& playerId, const int discardCount)
    -> std::vector<r::Vector2>
{
    const auto seats = getTableSeats();
    auto& player = ctx().player(playerId);
    const auto cardCount = not std::empty(player.hand) ? std::ssize(player.hand) : opponentCardCount(playerId);
    if (playerId == seats.bottom) {
        const auto [left, gapX] = myHandLayout(static_cast<std::size_t>(std::max<std::ptrdiff_t>(cardCount, 1)));
        const auto y = VirtualH - CardHeight - MyCardBorderMarginY;
        auto positions = std::vector<r::Vector2>{};
        positions.reserve(static_cast<std::size_t>(discardCount));
        for (auto i = std::max<std::ptrdiff_t>(0, cardCount - discardCount); i < cardCount; ++i) {
            positions.push_back({left + static_cast<float>(i) * gapX, y});
        }
        return positions;
    }
    const auto gapY = sideHandGapY(cardCount, player.tricksTaken);
    const auto totalHeight = (static_cast<float>(cardCount) - 1.f) * gapY + CardHeight;
    const auto x = playerId == seats.right ? VirtualW - CardWidth - CardBorderMargin : CardBorderMargin;
    const auto y = (VirtualH - totalHeight) * 0.5f;
    auto positions = std::vector<r::Vector2>{};
    positions.reserve(static_cast<std::size_t>(discardCount));
    for (auto i = std::max<std::ptrdiff_t>(0, cardCount - discardCount); i < cardCount; ++i) {
        positions.push_back({x, y + static_cast<float>(i) * gapY});
    }
    return positions;
}

[[nodiscard]] auto trickCollectionTargetPosition(const PlayerId& playerId) -> r::Vector2
{
    const auto seats = getTableSeats();
    if (playerId == seats.bottom) { return {VirtualW * 0.5f - CardWidth * 0.5f, VirtualH + CardHeight * 0.2f}; }
    if (playerId == seats.right) { return {VirtualW + CardWidth * 0.2f, VirtualH * 0.5f - CardHeight * 0.5f}; }
    if (playerId == seats.left) { return {-CardWidth * 1.2f, VirtualH * 0.5f - CardHeight * 0.5f}; }
    if (seats.top and playerId == *seats.top) { return {VirtualW * 0.5f - CardWidth * 0.5f, -CardHeight * 1.2f}; }
    return {VirtualW * 0.5f - CardWidth * 0.5f, VirtualH + CardHeight * 0.2f};
}

[[nodiscard]] auto trickCollectionDurationMs(const PlayerId& winnerPlayerId, const Card* talonCard = nullptr) -> double
{
    if (std::empty(winnerPlayerId)) { return 0.0; }
    const auto& slots = playSlots();
    const auto target = trickCollectionTargetPosition(winnerPlayerId);
    auto fromPositions = std::vector<r::Vector2>{};
    auto toPositions = std::vector<r::Vector2>{};
    const auto seats = getTableSeats();
    if (ctx().cardsOnTable.contains(seats.bottom)) {
        fromPositions.push_back(slots.bottom);
        toPositions.push_back(target);
    }
    if (ctx().cardsOnTable.contains(seats.left)) {
        fromPositions.push_back(slots.left);
        toPositions.push_back(target);
    }
    if (ctx().cardsOnTable.contains(seats.right)) {
        fromPositions.push_back(slots.right);
        toPositions.push_back(target);
    }
    if (talonCard != nullptr) {
        fromPositions.push_back(slots.top);
        toPositions.push_back(target);
    }
    return groupedAnchorMotionDurationMs(fromPositions, toPositions);
}

auto finalizeTrickCollection() -> void
{
    if (not std::empty(ctx().trickCollections)) { return; }
    if (ctx().showScoreSheetAfterTrickCollection) {
        ctx().scoreSheet.isVisible = true;
    } else {
        ctx().isGameFreezed = false;
    }
    ctx().showScoreSheetAfterTrickCollection = false;
}

auto startTrickCollection(const PlayerId& winnerPlayerId, const Card* talonCard = nullptr) -> void
{
    if (std::empty(winnerPlayerId)) {
        ctx().cardsOnTable.clear();
        finalizeTrickCollection();
        return;
    }

    playSound(ctx().sound.collectTrick);
    const auto& slots = playSlots();
    const auto startedAt = emscripten_get_now();
    const auto target = trickCollectionTargetPosition(winnerPlayerId);
    auto fromPositions = std::vector<r::Vector2>{};
    auto toPositions = std::vector<r::Vector2>{};
    const auto seats = getTableSeats();
    if (ctx().cardsOnTable.contains(seats.bottom)) {
        fromPositions.push_back(slots.bottom);
        toPositions.push_back(target);
    }
    if (ctx().cardsOnTable.contains(seats.left)) {
        fromPositions.push_back(slots.left);
        toPositions.push_back(target);
    }
    if (ctx().cardsOnTable.contains(seats.right)) {
        fromPositions.push_back(slots.right);
        toPositions.push_back(target);
    }
    if (talonCard != nullptr) {
        fromPositions.push_back(slots.top);
        toPositions.push_back(target);
    }
    const auto fromCenter = positionsCenter(fromPositions);
    const auto toCenter = positionsCenter(toPositions);
    const auto durationMs = groupedAnchorMotionDurationMs(fromPositions, toPositions);
    ctx().trickCollections.clear();
    if (ctx().cardsOnTable.contains(seats.bottom)) {
        ctx().trickCollections.push_back(
            TrickCollectionCard{
                ctx().cardsOnTable.at(seats.bottom),
                slots.bottom,
                target,
                fromCenter,
                toCenter,
                startedAt,
                durationMs});
    }
    if (ctx().cardsOnTable.contains(seats.left)) {
        ctx().trickCollections.push_back(
            TrickCollectionCard{
                ctx().cardsOnTable.at(seats.left), slots.left, target, fromCenter, toCenter, startedAt, durationMs});
    }
    if (ctx().cardsOnTable.contains(seats.right)) {
        ctx().trickCollections.push_back(
            TrickCollectionCard{
                ctx().cardsOnTable.at(seats.right), slots.right, target, fromCenter, toCenter, startedAt, durationMs});
    }
    if (talonCard != nullptr) {
        ctx().trickCollections.push_back(
            TrickCollectionCard{talonCard, slots.top, target, fromCenter, toCenter, startedAt, durationMs});
    }
    ctx().cardsOnTable.clear();
}

auto drawTrickCollections() -> void
{
    if (std::empty(ctx().trickCollections)) { return; }
    const auto now = emscripten_get_now();
    std::erase_if(ctx().trickCollections, [&](const TrickCollectionCard& card) {
        const auto progress = std::clamp((now - card.startedAt) / card.durationMs, 0.0, 1.0);
        const auto motionProgress = easeInCubic(static_cast<float>(progress));
        const auto center = Vector2Lerp(card.groupFromCenter, card.groupToCenter, motionProgress);
        const auto fromOffset = Vector2Subtract(card.from, card.groupFromCenter);
        const auto toOffset = Vector2Subtract(card.to, card.groupToCenter);
        const auto offset = Vector2Lerp(fromOffset, toOffset, motionProgress);
        const auto pos = Vector2Add(center, offset);
        drawFace(card.card->faceTexture(), pos);
        return progress >= 1.0;
    });
    finalizeTrickCollection();
}

auto startPendingTalonTransfer() -> void
{
    if (std::empty(ctx().pendingTalonReveal) || isTalonTransferAnimating()) { return; }
    const auto targetPlayerId = ctx().turnPlayerId;
    if (std::empty(targetPlayerId)) { return; }
    const auto fromPositions = pendingTalonRevealPositions();
    auto toPositions = std::vector<r::Vector2>{};
    const auto transferCount = static_cast<int>(std::size(ctx().pendingTalonReveal));
    const auto flipToBack = targetPlayerId != ctx().myPlayerId;
    if (flipToBack) {
        toPositions = hiddenHandTargetPositions(targetPlayerId, transferCount);
    } else {
        auto futureHand = ctx().myPlayer().hand;
        for (const auto cardName : ctx().pendingTalonReveal) { futureHand.emplace_back(&getCard(cardName)); }
        futureHand.sort(cardLess(&Card::name));
        const auto positions = myHandCardPositions(futureHand);
        for (const auto cardName : ctx().pendingTalonReveal) { toPositions.push_back(positions.at(cardName)); }
    }
    const auto fromCenter = positionsCenter(fromPositions);
    const auto toCenter = positionsCenter(toPositions);
    const auto durationMs = groupedAnchorMotionDurationMs(fromPositions, toPositions);
    if (!flipToBack) {
        auto futureHand = ctx().myPlayer().hand;
        for (const auto cardName : ctx().pendingTalonReveal) { futureHand.emplace_back(&getCard(cardName)); }
        futureHand.sort(cardLess(&Card::name));
        startMyHandReflowAnimation(futureHand, durationMs);
    } else {
        const auto currentCardCount = not std::empty(ctx().player(targetPlayerId).hand)
            ? std::ssize(ctx().player(targetPlayerId).hand)
            : opponentCardCount(targetPlayerId);
        startHiddenHandReflowAnimation(targetPlayerId, currentCardCount, currentCardCount + transferCount, durationMs);
    }
    const auto startedAt = emscripten_get_now();
    ctx().talonTransfers.clear();
    ctx().talonTransfers.reserve(std::size(ctx().pendingTalonReveal));
    for (const auto [i, cardName] : ctx().pendingTalonReveal | rv::enumerate) {
        ctx().talonTransfers.push_back(
            TalonTransferCard{
                &getCard(cardName),
                fromPositions.at(i),
                toPositions.at(i),
                fromCenter,
                toCenter,
                startedAt,
                durationMs,
                flipToBack});
    }
    ctx().talonTransferCards = ctx().pendingTalonReveal;
    ctx().talonTransferPlayerId = targetPlayerId;
    ctx().pendingTalonReveal.clear();
    ctx().pendingTalonRevealUntil = 0.0;
    ctx().pendingTalonRevealStartedAt = 0.0;
}

auto finalizePendingTalonTransfer() -> void
{
    if (std::empty(ctx().talonTransferCards) or isTalonTransferAnimating()) { return; }
    auto nextLastTrickOrTalon = ctx().lastTrickOrTalon;
    for (const auto cardName : ctx().talonTransferCards) {
        const auto& card = getCard(cardName);
        if (not rng::contains(nextLastTrickOrTalon, card.name)) { nextLastTrickOrTalon.push_back(card.name); }
        if (ctx().talonTransferPlayerId == ctx().myPlayerId and not rng::contains(ctx().myPlayer().hand, &card)) {
            ctx().myPlayer().hand.emplace_back(&card);
        }
    }
    setLastTrickOrTalon(std::move(nextLastTrickOrTalon));
    if (ctx().talonTransferPlayerId == ctx().myPlayerId) {
        ctx().myPlayer().sortCards();
    } else {
        const auto added = static_cast<int>(std::ssize(ctx().talonTransferCards));
        setOpponentCardCount(ctx().talonTransferPlayerId, opponentCardCount(ctx().talonTransferPlayerId) + added);
    }
    ctx().talonTransferCards.clear();
    ctx().talonTransferPlayerId.clear();
    ctx().myHandReflowAnimation.reset();
    ctx().hiddenHandReflowAnimations.clear();
}

auto drawTalonTransfers() -> void
{
    if (std::empty(ctx().talonTransfers)) { return; }
    const auto now = emscripten_get_now();
    std::erase_if(ctx().talonTransfers, [&](const TalonTransferCard& transfer) {
        const auto progress = std::clamp((now - transfer.startedAt) / transfer.durationMs, 0.0, 1.0);
        const auto motionProgress = easeInOutCubic(static_cast<float>(progress));
        const auto center = Vector2Lerp(transfer.groupFromCenter, transfer.groupToCenter, motionProgress);
        const auto fromOffset = Vector2Subtract(transfer.from, transfer.groupFromCenter);
        const auto toOffset = Vector2Subtract(transfer.to, transfer.groupToCenter);
        const auto offset = Vector2Lerp(fromOffset, toOffset, motionProgress);
        const auto pos = Vector2Add(center, offset);
        const auto flipProgress = static_cast<float>(progress);
        const auto visibleWidth = transfer.flipToBack
            ? CardWidth * std::abs(std::cos(std::numbers::pi_v<float> * flipProgress))
            : CardWidth;
        if (ctx().talonTransferPlayerId != ctx().myPlayerId) {
            const auto dest = r::Rectangle{
                pos.x + (CardWidth - visibleWidth) * 0.5f, pos.y, std::max(visibleWidth, 0.5f), CardHeight};
            if (transfer.flipToBack) {
                if (flipProgress < 0.5f) {
                    drawCardFace(*transfer.card, dest);
                } else {
                    drawBackCard(dest);
                }
            } else {
                drawCardFace(*transfer.card, dest);
            }
        }
        return progress >= 1.0;
    });
    finalizePendingTalonTransfer();
}

auto startMyTalonDiscardAnimation(const std::vector<CardNameView>& cardNames) -> void
{
    if (std::empty(cardNames)) { return; }
    playSound(ctx().sound.discardCards);
    const auto currentHand = ctx().myPlayer().hand;
    auto futureHand = currentHand;
    futureHand.remove_if([&](const Card* card) { return rng::contains(cardNames, card->name); });
    const auto target = talonDiscardTargetPosition(ctx().myPlayerId);
    auto fromPositions = std::vector<r::Vector2>{};
    for (const auto cardName : cardNames) {
        const auto it = ctx().cardPositions.find(cardName);
        if (it != ctx().cardPositions.end()) { fromPositions.push_back(it->second); }
    }
    if (std::empty(fromPositions)) { return; }
    const auto toPositions = std::vector<r::Vector2>(std::size(fromPositions), target);
    const auto fromCenter = positionsCenter(fromPositions);
    const auto toCenter = positionsCenter(toPositions);
    const auto durationMs = groupedAnchorMotionDurationMs(fromPositions, toPositions);
    startMyHandDiscardAnimation(currentHand, futureHand, durationMs);
    const auto startedAt = emscripten_get_now();
    for (const auto cardName : cardNames) {
        const auto it = ctx().cardPositions.find(cardName);
        if (it == ctx().cardPositions.end()) { continue; }
        ctx().talonDiscards.push_back(
            TalonDiscardCard{
                &getCard(cardName), it->second, target, fromCenter, toCenter, startedAt, durationMs, false, false});
    }
}

auto startHiddenTalonDiscardAnimation(const PlayerId& playerId, const int discardCount = 2) -> void
{
    if (discardCount <= 0) { return; }
    playSound(ctx().sound.discardCards);
    const auto currentCardCount = not std::empty(ctx().player(playerId).hand) ? std::ssize(ctx().player(playerId).hand)
                                                                              : opponentCardCount(playerId);
    const auto target = talonDiscardTargetPosition(playerId);
    const auto fromPositions = hiddenHandDiscardStartPositions(playerId, discardCount);
    const auto toPositions = std::vector<r::Vector2>(std::size(fromPositions), target);
    const auto fromCenter = positionsCenter(fromPositions);
    const auto toCenter = positionsCenter(toPositions);
    const auto durationMs = groupedAnchorMotionDurationMs(fromPositions, toPositions);
    startHiddenHandReflowAnimation(playerId, currentCardCount, currentCardCount - discardCount, durationMs);
    const auto startedAt = emscripten_get_now();
    for (const auto& from : fromPositions) {
        ctx().talonDiscards.push_back(
            TalonDiscardCard{nullptr, from, target, fromCenter, toCenter, startedAt, durationMs, false, true});
    }
}

auto drawTalonDiscards() -> void
{
    if (std::empty(ctx().talonDiscards)) { return; }
    const auto now = emscripten_get_now();
    std::erase_if(ctx().talonDiscards, [&](const TalonDiscardCard& discard) {
        const auto progress = std::clamp((now - discard.startedAt) / discard.durationMs, 0.0, 1.0);
        const auto isLocalDeclarerDiscard
            = ctx().myHandDiscardAnimation.has_value() && discard.card != nullptr && not discard.drawBackOnly;
        if (not isLocalDeclarerDiscard) {
            const auto motionProgress = easeInCubic(static_cast<float>(progress));
            const auto center = Vector2Lerp(discard.groupFromCenter, discard.groupToCenter, motionProgress);
            const auto fromOffset = Vector2Subtract(discard.from, discard.groupFromCenter);
            const auto toOffset = Vector2Subtract(discard.to, discard.groupToCenter);
            const auto offset = Vector2Lerp(fromOffset, toOffset, motionProgress);
            const auto pos = Vector2Add(center, offset);
            const auto visibleWidth = discard.flipToBack
                ? CardWidth * std::abs(std::cos(std::numbers::pi_v<float> * static_cast<float>(progress)))
                : CardWidth;
            const auto dest = r::Rectangle{
                pos.x + (CardWidth - visibleWidth) * 0.5f, pos.y, std::max(visibleWidth, 0.5f), CardHeight};
            if (discard.drawBackOnly) {
                drawBackCard(dest);
            } else if (discard.flipToBack) {
                if (progress < 0.5) {
                    drawCardFace(*discard.card, dest);
                } else {
                    drawBackCard(dest);
                }
            } else {
                drawCardFace(*discard.card, dest);
            }
        }
        return progress >= 1.0;
    });
    if (std::empty(ctx().talonDiscards)) { ctx().myHandDiscardAnimation.reset(); }
}

auto sendMessage(const EMSCRIPTEN_WEBSOCKET_T ws, const Message& msg) -> bool
{
    if (ws == 0) {
        PREF_W("error: ws is not open");
        return false;
    }
    auto data = msg.SerializeAsString();
    if (const auto result = emscripten_websocket_send_binary(ws, data.data(), std::size(data));
        result != EMSCRIPTEN_RESULT_SUCCESS) {
        PREF_W("error: {}, method: {}", emResult(result), msg.method());
        return false;
    }
    return true;
}

[[nodiscard]] auto makeMessage(const EmscriptenWebSocketMessageEvent& event) -> std::optional<Message>
{
    if (event.isText) {
        PREF_W("error: expect binary data");
        return {};
    }
    if (auto result = Message{}; result.ParseFromArray(event.data, static_cast<int>(event.numBytes))) { return result; }
    PREF_W("error: failed to make Message from array");
    return {};
}

// What this client is, told with every login: the server keeps it with the session of the player
[[nodiscard]] auto makeClientInfo() -> ClientInfo
{
    auto result = ClientInfo{};
#ifdef __EMSCRIPTEN__
    result.set_kind(ClientKind::CLIENT_WEB);
#else // __EMSCRIPTEN__
    result.set_kind(ClientKind::CLIENT_NATIVE);
#endif // __EMSCRIPTEN__
    result.set_version(std::string{ClientVersion});
    return result;
}

[[nodiscard]] auto makeLoginRequest(const PlayerName& playerName, const std::string& password) -> LoginRequest
{
    auto result = LoginRequest{};
    result.set_player_name(playerName);
    result.set_password(password);
    *result.mutable_client() = makeClientInfo();
    return result;
}

[[nodiscard]] auto makeSignUpRequest(const PlayerName& playerName, const std::string& password) -> SignUpRequest
{
    auto result = SignUpRequest{};
    result.set_player_name(playerName);
    result.set_password(password);
    *result.mutable_client() = makeClientInfo();
    return result;
}

[[nodiscard]] auto makeAuthRequest(const PlayerId& playerId, const std::string& authToken) -> AuthRequest
{
    auto result = AuthRequest{};
    result.set_player_id(playerId);
    result.set_auth_token(authToken);
    *result.mutable_client() = makeClientInfo();
    return result;
}

[[nodiscard]] auto makeLogout(const PlayerId& playerId, const std::string& authToken) -> Logout
{
    auto result = Logout{};
    result.set_player_id(playerId);
    result.set_auth_token(authToken);
    return result;
}

[[nodiscard]] auto makeReadyCheck(const PlayerId& playerId, const ReadyCheckState& state) -> ReadyCheck
{
    auto result = ReadyCheck{};
    result.set_player_id(playerId);
    result.set_state(state);
    if (state != ReadyCheckState::REQUESTED) {
        result.set_round_id(ctx().readyCheckRound);
    } else {
        for (const auto& id : ctx().players | rv::keys) {
            if (ctx().isLivePlayer(id)) { result.add_roster_player_id(id); }
        }
        if (ctx().hasSubscription
            and ctx().partyKind == PartyKind::PARTY
            and not hasOtherHuman()
            and ctx().hasBots()
            and not ctx().practiceDecisionOdds) {
            result.set_disable_decision_odds(true);
        }
    }
    return result;
}

[[nodiscard]] auto makeBidding(const std::string& playerId, const std::string& bid) -> Bidding
{
    auto result = Bidding{};
    result.set_player_id(playerId);
    result.set_bid(bid);
    return result;
}

[[nodiscard]] auto makeDiscardTalon(
    const std::string& playerId, const std::string& bid, const std::vector<CardNameView>& discardedTalon)
    -> DiscardTalon
{
    auto result = DiscardTalon{};
    result.set_player_id(playerId);
    result.set_bid(bid);
    for (const auto card : discardedTalon) { result.add_cards(std::string{card}); }
    return result;
}

[[nodiscard]] auto makeWhisting(const std::string& playerId, const std::string& choice) -> Whisting
{
    auto result = Whisting{};
    result.set_player_id(playerId);
    result.set_choice(choice);
    return result;
}

[[nodiscard]] auto makeHowToPlay(const std::string& playerId, const std::string& choice) -> HowToPlay
{
    auto result = HowToPlay{};
    result.set_player_id(playerId);
    result.set_choice(choice);
    return result;
}

[[nodiscard]] auto makeOffer(
    const std::string& playerId, const Offer offer, const int tricks, const bool declineForDeal) -> MakeOffer
{
    auto result = MakeOffer{};
    result.set_player_id(playerId);
    result.set_offer(offer);
    result.set_tricks(tricks);
    result.set_decline_for_deal(declineForDeal);
    return result;
}

[[nodiscard]] auto makePlayCard(const std::string& playerId, const CardNameView cardName) -> PlayCard
{
    auto result = PlayCard{};
    result.set_player_id(playerId);
    result.set_card(std::string{cardName});
    return result;
}

[[nodiscard]] auto makeLog(const std::string& playerId, const std::string& text) -> Log
{
    auto result = Log{};
    result.set_player_id(playerId);
    result.set_text(text);
    return result;
}

[[nodiscard]] auto makeSpeechBubble(const std::string& playerId, const std::string& text) -> SpeechBubble
{
    auto result = SpeechBubble{};
    result.set_player_id(playerId);
    result.set_text(text);
    return result;
}

[[nodiscard]] auto makeAudioSignal(
    const std::string& fromPlayerId, const std::string& toPlayerId, const std::string& kind, const std::string& data)
    -> AudioSignal
{
    auto result = AudioSignal{};
    PREF_DD(fromPlayerId, toPlayerId, kind, data);
    result.set_from_player_id(fromPlayerId);
    result.set_to_player_id(toPlayerId);
    result.set_kind(kind);
    result.set_data(data);
    return result;
}

[[nodiscard]] auto makePingPong(const int id) -> PingPong
{
    auto result = PingPong{};
    result.set_id(id);
    return result;
}

// The login didn't work out: the player stays at its window and is told why
auto failLogin(const GameText error, std::string detail = {}) -> void
{
    ctx().credentialToRemember.reset();
    ctx().isLoginPending = false;
    ctx().loginError = error;
    auto& window = ctx().announcementWindow;
    if (window.isLoginNotice) { window.clear(); }
    if (error == GameText::ServerMaintenance) {
        ctx().loginErrorDetail.clear();
        if (not std::empty(detail)) {
            window.clear();
            window.setText(detail);
            window.kind = AnnouncementKind::ANNOUNCEMENT_MESSAGE;
            window.title = GameText::MaintenanceTitle;
            window.isLoginNotice = true;
            if (window.isVisible()) { raiseWindow(WindowId::Announcement); }
        }
        return;
    }
    // Start the administrator's text on its own line so its first Markdown marker is recognized.
    if (not std::empty(detail)) {
        window.clear();
        window.setText(fmt::format("{}\n{}", ctx().localizeText(error), detail));
        window.kind = AnnouncementKind::ANNOUNCEMENT_MESSAGE;
        window.visibleUntil = 0.0;
        window.isLoginNotice = true;
        if (window.isVisible()) { raiseWindow(WindowId::Announcement); }
    }
    ctx().loginErrorDetail = std::move(detail);
}

// Until when a ban lasts (or that it is for good), and why: a line under the error of the login
[[nodiscard]] auto banDetail(const BanNotice& ban) -> std::string
{
    auto result = ban.until() == 0 ? ctx().localizeText(GameText::SuspendedForGood)
                                   : fmt::format(
                                         "{} {} {}.",
                                         ctx().localizeText(GameText::SuspendedUntil),
                                         formatDate(ban.until()),
                                         formatTime(ban.until()));
    if (not std::empty(ban.reason())) {
        result += fmt::format(" {} {}", ctx().localizeText(GameText::BanReason), ban.reason());
    }
    return result;
}

// The password is kept until the answer: a user who hasn't accepted the terms of use yet is asked to, and the login is
// sent again with it when they do (`answerLoginTerms`)
auto sendLoginRequest(const bool acceptTerms = false) -> void
{
    auto request = makeLoginRequest(ctx().myPlayerName, ctx().password);
    request.set_accept_terms(acceptTerms);
    // The password is sent in plain text; that's why SSL (wss://) is required in prod.
    if (not sendMessage(ctx().ws, makeMessage(request))) {
        ctx().password.clear();
        ctx().isLoginInProgress = false;
        failLogin(GameText::ServerIsUnavailable);
    }
}

// The sign-up didn't work out: the player stays at its window and is told why
auto failSignUp(const GameText error) -> void
{
    ctx().credentialToRemember.reset();
    ctx().signUp.isPending = false;
    ctx().signUp.error = error;
}

auto sendSignUpRequest() -> void
{
    auto _ = gsl::finally([] { ctx().password.clear(); });
    // The password is sent in plain text, as with the login
    if (not sendMessage(ctx().ws, makeMessage(makeSignUpRequest(ctx().myPlayerName, ctx().password)))) {
        failSignUp(GameText::SignUpFailed);
    }
}

auto sendAuthRequest(const bool acceptTerms = false) -> void
{
    auto request = makeAuthRequest(ctx().myPlayerId, ctx().authToken);
    request.set_accept_terms(acceptTerms);
    if (not sendMessage(ctx().ws, makeMessage(request))) { ctx().isLoginInProgress = false; }
}

// Sent from the window of the deletion, answered with DeleteAccountResponse (`handleDeleteAccountResponse`)
auto sendDeleteAccount(const std::string& password) -> void
{
    auto request = DeleteAccount{};
    request.set_player_id(ctx().myPlayerId);
    request.set_password(password);
    sendMessage(ctx().ws, makeMessage(request));
}

// Sent from the window of the profile, answered with ChangeNameResponse (`handleChangeNameResponse`)
auto sendChangeName(const PlayerNameView newName) -> bool
{
    auto request = ChangeName{};
    request.set_player_id(ctx().myPlayerId);
    request.set_new_name(std::string{newName});
    return sendMessage(ctx().ws, makeMessage(request));
}

// Answered with ChangePasswordResponse (`handleChangePasswordResponse`)
auto sendChangePassword(const std::string& password, const std::string& newPassword) -> bool
{
    auto request = ChangePassword{};
    request.set_player_id(ctx().myPlayerId);
    request.set_password(password);
    request.set_new_password(newPassword);
    return sendMessage(ctx().ws, makeMessage(request));
}

// A PNG of the player's picture, or none (empty): answered with SetAvatarResponse (`handleSetAvatarResponse`)
auto sendSetAvatar(const std::string& image) -> bool
{
    auto request = SetAvatar{};
    request.set_player_id(ctx().myPlayerId);
    request.set_image(image);
    return sendMessage(ctx().ws, makeMessage(request));
}

// Whether the player is in the ladder of the others: answered with LadderVisibility (`handleLadderVisibility`)
auto sendLadderVisibilityRequest() -> bool
{
    auto request = LadderVisibilityRequest{};
    request.set_player_id(ctx().myPlayerId);
    return sendMessage(ctx().ws, makeMessage(request));
}

// The player leaves the ladder of the others, or comes back to it: answered with LadderVisibility
auto sendSetLadderVisibility(const bool hidden) -> bool
{
    auto request = SetLadderVisibility{};
    request.set_player_id(ctx().myPlayerId);
    request.set_hidden(hidden);
    return sendMessage(ctx().ws, makeMessage(request));
}

// How long a picture asked for and not got isn't asked for again
inline constexpr auto AvatarRetryPeriod = 10.0; // seconds

// The pictures drawn in this frame that the client doesn't have, or not of the version the server said: asked for in
// one request, at most `MaxAvatarsPerRequest` (the rest in the next frames). Answered with Avatars (`handleAvatars`).
auto requestAvatars() -> void
{
    auto& wanted = ctx().wantedAvatars;
    if (std::empty(wanted) or not ctx().isLoggedIn) {
        wanted.clear();
        return;
    }
    const auto now = ctx().window.GetTime();
    auto request = AvatarRequest{};
    request.set_player_id(ctx().myPlayerId);
    for (const auto& [playerId, version] : wanted) {
        if (std::cmp_greater_equal(request.player_ids_size(), MaxAvatarsPerRequest)) { break; }
        const auto it = ctx().requestedAvatars.find(playerId);
        if (it != std::end(ctx().requestedAvatars)
            and it->second.first == version
            and now - it->second.second < AvatarRetryPeriod) {
            continue;
        }
        request.add_player_ids(playerId);
        ctx().requestedAvatars.insert_or_assign(playerId, std::pair{version, now});
    }
    wanted.clear();
    if (request.player_ids_size() == 0) { return; }
    PREF_DD(request.player_ids_size());
    sendMessage(ctx().ws, makeMessage(request));
}

auto sendLogout() -> void
{ sendMessage(ctx().ws, makeMessage(makeLogout(ctx().myPlayerId, ctx().authToken))); }

// Actions to play close the window for deleting the account.
auto closeDeleteAccountWindow() -> void
{ ctx().deleteAccountWindow.hide(); }

auto sendReadyCheck(const ReadyCheckState state) -> void
{
    closeDeleteAccountWindow();
    sendMessage(ctx().ws, makeMessage(makeReadyCheck(ctx().myPlayerId, state)));
}

auto sendFriendsRequest() -> void
{
    auto request = FriendsRequest{};
    request.set_player_id(ctx().myPlayerId);
    sendMessage(ctx().ws, makeMessage(request));
}

// The standings of the current season, with the rows of the other players at the table
auto sendLadderStandingsRequest() -> void
{
    auto request = LadderStandingsRequest{};
    request.set_player_id(ctx().myPlayerId);
    for (const auto& player : ctx().players | rv::values) {
        if (player.id != ctx().myPlayerId) { request.add_player_ids(player.id); }
    }
    sendMessage(ctx().ws, makeMessage(request));
}

auto sendSearchUsers(const std::string& query) -> void
{
    auto request = SearchUsers{};
    request.set_player_id(ctx().myPlayerId);
    request.set_query(query);
    sendMessage(ctx().ws, makeMessage(request));
}

// What the player sees of the friends changes at once, before the server tells it again (`FriendsRequest`)
auto erasePendingFriendRequest(std::vector<PendingFriendRequest>& requests, const PlayerIdView playerId) -> void
{
    std::erase_if(requests, [&](const PendingFriendRequest& request) { return request.id == playerId; });
}

// Asks the player to be friends: the request waits for their answer
auto sendFriendRequest(const PlayerId& toId, const PlayerName& name) -> bool
{
    auto request = FriendRequest{};
    request.set_player_id(ctx().myPlayerId);
    request.set_to_player_id(toId);
    if (not sendMessage(ctx().ws, makeMessage(request))) { return false; }
    auto& panel = ctx().friendsPanel;
    auto& outgoing = panel.outgoing;
    if (not rng::contains(outgoing, toId, &PendingFriendRequest::id)) {
        outgoing.push_back({.id = toId, .name = name});
    }
    if (not panel.hasSnapshot) {
        ctx().findFriendsWindow.updateResultRelation(toId, UserRelation::RELATION_REQUEST_SENT);
    }
    return true;
}

// Accepts or declines the friend request of the player
auto sendFriendRequestReply(const PlayerId& fromId, const bool accept) -> void
{
    auto reply = FriendRequestReply{};
    reply.set_player_id(ctx().myPlayerId);
    reply.set_from_player_id(fromId);
    reply.set_accept(accept);
    sendMessage(ctx().ws, makeMessage(reply));
    auto& panel = ctx().friendsPanel;
    const auto it = rng::find(panel.incoming, fromId, &PendingFriendRequest::id);
    if (accept and it != std::end(panel.incoming) and not rng::contains(panel.friends, fromId, &FriendEntry::id)) {
        panel.friends.push_back({.id = fromId, .name = it->name});
    }
    erasePendingFriendRequest(panel.incoming, fromId);
}

auto sendCancelFriendRequest(const PlayerId& toId) -> bool
{
    auto request = CancelFriendRequest{};
    request.set_player_id(ctx().myPlayerId);
    request.set_to_player_id(toId);
    if (not sendMessage(ctx().ws, makeMessage(request))) { return false; }
    auto& panel = ctx().friendsPanel;
    erasePendingFriendRequest(panel.outgoing, toId);
    if (not panel.hasSnapshot) { ctx().findFriendsWindow.updateResultRelation(toId, UserRelation::RELATION_NONE); }
    return true;
}

// The friendship is over for both at once: the friend isn't asked
auto sendRemoveFriend(const PlayerId& friendId) -> void
{
    auto request = RemoveFriend{};
    request.set_player_id(ctx().myPlayerId);
    request.set_friend_id(friendId);
    sendMessage(ctx().ws, makeMessage(request));
    std::erase_if(ctx().friendsPanel.friends, [&](const FriendEntry& f) { return f.id == friendId; });
    ctx().friendsPanel.invited.erase(friendId);
}

// Separate tabs and reloads start from different seeds, and reconnecting does not reset this counter.
auto nextJoinRequestId() -> std::uint64_t
{
    static auto lastId = [] {
        auto random = std::random_device{};
        const auto high = std::uint64_t{random()};
        const auto low = std::uint64_t{random()};
        return ((high << 32) | low) >> 1;
    }();
    return ++lastId;
}

// Invites the friend to the party of the player, asks the friend to let the player into theirs, or lets in the
// friend who has asked
auto sendPartyInvite(const PlayerId& friendId, const PartyInviteKind kind, const std::uint64_t joinRequestId) -> bool
{
    if (isPractice() or ctx().isGameStarted or not lobbyActionAvailable()) { return false; }
    auto invite = PartyInvite{};
    invite.set_kind(kind);
    invite.set_join_request_id(joinRequestId);
    invite.set_from_player_id(ctx().myPlayerId);
    invite.set_to_player_id(friendId);
    return sendMessage(ctx().ws, makeMessage(invite));
}

auto sendCancelPartyInvite(const PlayerId& friendId, const PartyInviteKind kind, const std::uint64_t joinRequestId)
    -> bool
{
    auto cancel = CancelPartyInvite{};
    cancel.set_from_player_id(ctx().myPlayerId);
    cancel.set_to_player_id(friendId);
    cancel.set_kind(kind);
    cancel.set_join_request_id(joinRequestId);
    return sendMessage(ctx().ws, makeMessage(cancel));
}

auto sendPartyInviteReply(const PlayerId& fromId, const PartyInviteState state, const std::uint64_t joinRequestId)
    -> void
{
    auto reply = PartyInviteReply{};
    reply.set_from_player_id(fromId);
    reply.set_to_player_id(ctx().myPlayerId);
    reply.set_state(state);
    reply.set_join_request_id(joinRequestId);
    sendMessage(ctx().ws, makeMessage(reply));
}

auto sendFindMatch(const bool isRetry = false) -> void
{
    if (not isRetry and ctx().lobbyAction != Context::LobbyAction::None) { return; }
    auto request = FindMatch{};
    request.set_player_id(ctx().myPlayerId);
    request.set_retry(isRetry);
    if (not isRetry) { closeDeleteAccountWindow(); } // a retry is sent by the client itself
    if (sendMessage(ctx().ws, makeMessage(request)) and not isRetry) {
        ctx().lobbyAction = Context::LobbyAction::FindMatch;
    }
}

auto sendAddBot() -> void
{
    if (not canAddBot()) { return; }
    closeDeleteAccountWindow();
    auto request = AddBot{};
    request.set_player_id(ctx().myPlayerId);
    if (sendMessage(ctx().ws, makeMessage(request))) { ctx().lobbyAction = Context::LobbyAction::AddBot; }
}

auto sendLeaveParty() -> void
{
    if (isPractice() and ctx().lobbyAction == Context::LobbyAction::LeavePractice) { return; }
    closeDeleteAccountWindow();
    auto request = LeaveParty{};
    request.set_player_id(ctx().myPlayerId);
    if (not sendMessage(ctx().ws, makeMessage(request))) { return; }
    if (isPractice()) { ctx().lobbyAction = Context::LobbyAction::LeavePractice; }
    // The player is leaving: the cues and the ready check sounds of this table, played or still to be, are over.
    ctx().sound.withoutTableSounds();
}

auto clearDecisionOdds() -> void
{ ctx().decisionOdds.clear(); }

[[nodiscard]] auto isChoosingContractAfterDiscard() -> bool
{ return ctx().stage == GameStage::TALON_PICKING and ctx().bidding.isVisible and ctx().discardedTalon.size() == 2U; }

[[nodiscard]] auto decisionOddsMatchDiscard(const auto& discardCards) -> bool
{
    if (not isChoosingContractAfterDiscard()) { return std::empty(discardCards); }
    return std::size(discardCards) == 2
        and rng::all_of(ctx().discardedTalon, [&](const auto card) { return rng::contains(discardCards, card); });
}

[[nodiscard]] auto activeDecisionOdds() -> const DecisionOddsState*
{
    if (not isDecisionOddsActive()) { return nullptr; }
    const auto& odds = ctx().decisionOdds;
    if (odds.stage == GameStage::UNKNOWN or odds.stage != ctx().stage or odds.playerId != ctx().turnPlayerId) {
        return nullptr;
    }
    if (odds.stage == GameStage::TALON_PICKING and not decisionOddsMatchDiscard(odds.discardCards)) { return nullptr; }
    return &odds;
}

[[nodiscard]] auto findDecisionOddsOption(const DecisionOddsState& odds, const std::string_view key)
    -> const DecisionOddsOptionState*
{
    const auto it = rng::find(odds.options, key, &DecisionOddsOptionState::key);
    return it == odds.options.end() ? nullptr : &*it;
}

[[nodiscard]] auto oddsMeasureText(const OddsMeasure measure) -> GameText
{
    switch (measure) {
    case ODDS_MAKE_CONTRACT: return GameText::OddsMakeContract;
    case ODDS_BID_AND_ALL_PASS: return GameText::OddsBidAndAllPass;
    case ODDS_BID_AND_DEFEND: return GameText::OddsBidAndDefend;
    case ODDS_WHIST_AND_PASS: return GameText::OddsWhistAndPass;
    case ODDS_WHIST_AND_HALF_WHIST: return GameText::OddsWhistAndHalfWhist;
    case ODDS_CATCH_AND_TRUST: return GameText::OddsCatchAndTrust;
    case ODDS_CHECK_AND_TRUST: return GameText::OddsCheckAndTrust;
    case ODDS_MEET_WHIST_OBLIGATION: return GameText::OddsMeetWhistObligation;
    case ODDS_SET_DECLARER: return GameText::OddsSetDeclarer;
    case ODDS_TAKE_ZERO_TRICKS: return GameText::OddsTakeZeroTricks;
    case ODDS_NON_NEGATIVE_ALL_PASS: return GameText::OddsNonNegativeAllPass;
    case ODDS_MEASURE_NONE:
    case OddsMeasure_INT_MIN_SENTINEL_DO_NOT_USE_:
    case OddsMeasure_INT_MAX_SENTINEL_DO_NOT_USE_: return GameText::None;
    }
    return GameText::None;
}

[[nodiscard]] auto oddsReasonText(const OddsRecommendationReason reason) -> GameText
{
    switch (reason) {
    case ODDS_REASON_EXPECTED_SCORE: return GameText::OddsReasonExpectedScore;
    case ODDS_REASON_LOWEST_BID: return GameText::OddsReasonLowestBid;
    case ODDS_REASON_AUCTION_PASS: return GameText::OddsReasonAuctionPass;
    case ODDS_REASON_OPEN_ADVANTAGE: return GameText::OddsReasonOpenAdvantage;
    case ODDS_REASON_CLOSED_DEFAULT: return GameText::OddsReasonClosedDefault;
    case ODDS_REASON_DOWN_THREE: return GameText::OddsReasonDownThree;
    case ODDS_REASON_ONLY_CHOICE: return GameText::OddsReasonOnlyChoice;
    case ODDS_REASON_DISCARD_SCORE: return GameText::OddsReasonDiscardScore;
    case ODDS_REASON_NONE:
    case OddsRecommendationReason_INT_MIN_SENTINEL_DO_NOT_USE_:
    case OddsRecommendationReason_INT_MAX_SENTINEL_DO_NOT_USE_: return GameText::None;
    }
    return GameText::None;
}

auto sendRequestDecisionOdds() -> void
{
    if (not isDecisionOddsActive()
        or not isMyTurn()
        or not isChoosingContractAfterDiscard()
        or ctx().gamePause.id != 0) {
        return;
    }
    auto request = RequestDecisionOdds{};
    for (const auto card : ctx().discardedTalon) { request.add_discard_cards(std::string{card}); }
    if (not sendMessage(ctx().ws, makeMessage(request))) { ctx().decisionOdds.unavailable = true; }
}

auto sendBidding(const std::string& bid) -> bool
{ return sendMessage(ctx().ws, makeMessage(makeBidding(ctx().myPlayerId, bid))); }

auto sendDiscardTalon(const std::string& bid) -> bool
{
    static const auto NoCards = std::vector<CardNameView>{};
    return sendMessage(
        ctx().ws,
        makeMessage(makeDiscardTalon(ctx().myPlayerId, bid, bid == PREF_PASS ? NoCards : ctx().discardedTalon)));
}

auto sendWhisting(const std::string& choice) -> bool
{ return sendMessage(ctx().ws, makeMessage(makeWhisting(ctx().myPlayerId, choice))); }

auto sendHowToPlay(const std::string& choice) -> bool
{ return sendMessage(ctx().ws, makeMessage(makeHowToPlay(ctx().myPlayerId, choice))); }

auto sendMakeOffer(const Offer offer, const int tricks = 0, const bool declineForDeal = false) -> bool
{
    if (offer == Offer::OFFER_REQUESTED and areMyOffersBlocked()) { return false; }
    assert(not declineForDeal or offer == Offer::OFFER_DECLINED);
    const auto sent = sendMessage(ctx().ws, makeMessage(makeOffer(ctx().myPlayerId, offer, tricks, declineForDeal)));
    if (sent and (isPractice() or declineForDeal)) { ctx().gameInput.offerInFlight = true; }
    return sent;
}

auto sendPlayCard(const PlayerId& playerId, const CardNameView cardName) -> void
{
    if (sendMessage(ctx().ws, makeMessage(makePlayCard(playerId, cardName)))) {
        ctx().gameInput.cardPlay = GameInput::CardPlay{playerId, cardName};
    }
}

auto sendGamePauseRequest(const std::uint64_t id) -> void
{
    auto request = GamePauseRequest{};
    request.set_pause(id == 0);
    request.set_pause_id(id);
    sendMessage(ctx().ws, makeMessage(request));
}

[[maybe_unused]] auto sendLog(const std::string& text) -> void
{ sendMessage(ctx().ws, makeMessage(makeLog(ctx().myPlayerId, text))); }

auto sendSpeechBubble(const std::string& text) -> bool
{ return sendMessage(ctx().ws, makeMessage(makeSpeechBubble(ctx().myPlayerId, text))); }

auto sendAudioSignal(const std::string& toPlayerId, const std::string& kind, const std::string& data) -> void
{
    PREF_DD(toPlayerId, kind, data);
    if (not ctx().hasSubscription
        or isPractice()
        or (not ctx().settingsMenu.voiceChat and kind != "bye")
        or toPlayerId == ctx().myPlayerId) {
        return;
    }
    sendMessage(ctx().ws, makeMessage(makeAudioSignal(ctx().myPlayerId, toPlayerId, kind, data)));
}

[[nodiscard]] auto sendPingPong(const std::int32_t id) -> bool
{ return sendMessage(ctx().ws, makeMessage(makePingPong(id))); }

template<typename Rep, typename Period, typename Func>
auto waitFor(const std::chrono::duration<Rep, Period> duration, Func func, void* ud) -> void
{
    emscripten_async_call(
        func, ud, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()));
}

template<typename Rep, typename Period, typename Func>
auto waitFor(const std::chrono::duration<Rep, Period> duration, Func func) -> void
{
    waitFor(
        duration,
        [](void* ud) {
            auto* f = static_cast<std::function<void()>*>(ud);
            const auto _ = gsl::finally([&] { delete f; });
            (*f)();
        },
        new std::function<void()>{std::move(func)});
}

auto repeatPingPong() -> void;

auto shedulePingPong() -> void
{
    waitFor(Ping::Interval, [] { repeatPingPong(); });
}

auto repeatPingPong() -> void
{
    static auto id = 0;
    const auto now = emscripten_get_now();
    ctx().ping.sentAt[++id] = now;
    if (not sendPingPong(id)) {
        ctx().ping.rtt = static_cast<double>(Ping::InvalidRtt);
        return;
    }
    shedulePingPong();
}

[[nodiscard]] auto reconnectClock() -> double
{ return ctx().gamePause.reconnectHeldAt.value_or(ctx().window.GetTime()); }

// Only the reconnect countdown freezes: the pause's resume lockout keeps using the window clock.
auto holdReconnectCountdowns(const bool hold) -> void
{
    auto& heldAt = ctx().gamePause.reconnectHeldAt;
    const auto now = ctx().window.GetTime();
    if (hold) {
        if (not heldAt) { heldAt = now; }
    } else if (heldAt) {
        for (auto& player : players()) {
            if (player.reconnectDeadline) { *player.reconnectDeadline += now - *heldAt; }
        }
        heldAt.reset();
    }
}

auto clearGamePause() -> void
{
    holdReconnectCountdowns(false);
    ctx().gamePause = {};
    ctx().gameClock = {};
    ctx().timeControl = {};
}

auto setPlayerConnection(Player& player, const auto& state) -> void
{
    player.disconnected = not player.isBot and state.disconnected();
    player.reconnectDeadline.reset();
    if (player.disconnected and state.has_reconnect_left_sec()) {
        player.reconnectDeadline = reconnectClock() + state.reconnect_left_sec();
    }
}

// The players of the table: a party (with or without bots), a match, or active practice.
auto setParty(const auto& response) -> void
{
    ctx().players.clear();
    ctx().tableOrder.clear();
    ctx().gameOrder.clear();
    ctx().readyCheckRound = 0;
    ctx().readyCheckHighWater = 0;
    ctx().departedPlayers.clear();
    for (const auto& p : response.players()) {
        auto playerId = std::string{p.player_id()};
        auto player = Player{playerId, std::string{p.player_name()}};
        player.isBot = p.bot();
        player.subscription = not p.bot() and p.subscription();
        setPlayerConnection(player, p);
        player.avatarVersion = p.bot() ? 0 : p.avatar_version();
        if (playerId == ctx().myPlayerId) { ctx().hasSubscription = p.subscription(); }
        if (not p.bot()) {
            if (ctx().ladderMmr.contains(playerId)) { player.totalMmr = ctx().ladderMmr.at(playerId); }
            if (ctx().ladderAwards.contains(playerId)) { player.awards = ctx().ladderAwards.at(playerId); }
        }
        ctx().players.insert_or_assign(std::move(playerId), std::move(player));
    }
    ctx().partyKind = response.kind();
    ctx().isDecisionOddsEnabled = false;
    ctx().readyCheckPopUp.isVisible = false;
    // Parties, including ones with bots, ask from the lobby. The server asks the players of a match itself.
    ctx().startGameButton.isVisible = ctx().canStartGame() and ctx().partyKind == PartyKind::PARTY;
}

auto updateScoreboardTable() -> void;

auto finishLogin(auto& response) -> void
{
    if (isPractice() or response.kind() == PartyKind::PRACTICE) {
        // A reconnect may find a different deal, a finished practice table, or a solo seat after a timeout.
        // Let the new snapshot rebuild the table and invalidate old deal animations and end-screen timers.
        ++ctx().gameEpoch;
        clearGamePause();
        ctx().clear();
        ctx().scoreSheet.clear();
        ctx().gameOverWindow = {};
        ctx().logoutMessage.isVisible = false;
        ctx().stage = response.stage();
        ctx().isGameStarted = ctx().stage != GameStage::UNKNOWN;
        ctx().practiceReplay = {};
        ctx().practiceReplay.awaitingSnapshot = ctx().isGameStarted;
        if (not ctx().isGameStarted) { ctx().sound.stopAllMusic(); }
    }
    ctx().lobbyAction = Context::LobbyAction::None;
    setParty(response);
    // the scoreboard opens at once, with the games the client has (none after a logout) until `UserGames` comes
    updateScoreboardTable();
    ctx().friendsPanel.clear();
    ctx().findFriendsWindow.hide();
    ctx().partyPopUp = {};
    if (ctx().announcementWindow.isLoginNotice) { ctx().announcementWindow.clear(); }
    repeatPingPong();
    ctx().isLoggedIn = true;
    // who the friends are, also for a player who comes back to a game: the players at the table who aren't friends
    // get a `+`. Asking for them, the player is told whenever they change.
    sendFriendsRequest();
    ctx().friendsPanel.requestedAt = ctx().window.GetTime();
    ctx().isLoginInProgress = false;
    voiceSignalingReady = true;
    if (voiceAvailable()) {
        initAudioEngine();
    } else {
        teardownAudioEngine();
    }
    if (ctx().isGameStarted) { playMusic(ctx().sound.soundTrack, ctx().sound.isSoundTrackPaused); }
}

auto handleLoginResponse(const Message& msg) -> void
{
    const auto loginResponse = makeMethod<LoginResponse>(msg);
    if (not loginResponse) { return; }
    // the password is right, the terms of use aren't accepted yet: shown, the login waits for them
    if (loginResponse->terms_required() and not ctx().signUp.isPending) {
        PREF_DI(loginResponse->error());
        ctx().loginTerms = LoginTerms{.isVisible = true, .window = {}};
        return;
    }
    ctx().password.clear();
    if (const auto& error = loginResponse->error(); not std::empty(error)) {
        PREF_DW(error);
        ctx().isLoginInProgress = false;
        // the user is made, there is no table for them: they log in later
        if (ctx().signUp.isPending) {
            failSignUp(error == "server is full" ? GameText::ServerIsFull : GameText::SignUpFailed);
        } else if (error == "banned") {
            failLogin(GameText::AccountSuspended, loginResponse->has_ban() ? banDetail(loginResponse->ban()) : "");
        } else if (error == "maintenance") {
            failLogin(GameText::ServerMaintenance, std::string{loginResponse->maintenance()});
        } else if (error == "server is full") {
            failLogin(GameText::ServerIsFull);
        } else if (error.ends_with("wrong password")) {
            failLogin(GameText::WrongNameOrPassword);
        } else {
            failLogin(GameText::LoginFailed);
        }
        return;
    }
    ctx().signUp = {}; // a player who has signed up is logged in
    ctx().isLoginPending = false;
    ctx().loginError = GameText::None;
    ctx().loginNotice = GameText::None;
    ctx().stage = loginResponse->stage();
    if (ctx().stage != GameStage::UNKNOWN) {
        ctx().isGameStarted = true;
    } else {
        clearGamePause();
    }
    PREF_D("playerId: {}, stage: {}", loginResponse->player_id(), GameStage_Name(ctx().stage));
    ctx().myPlayerId = std::string{loginResponse->player_id()};
    ctx().authToken = std::string{loginResponse->auth_token()};
    saveToLocalStoragePlayerId();
    saveToLocalStorageAuthToken();
    saveSessionCookies();
    if (const auto credential = std::exchange(ctx().credentialToRemember, std::nullopt)) {
        storePasswordCredential(credential->first, credential->second);
    }
    finishLogin(*loginResponse);
}

auto forgetSession(const char* reason, bool keepsToken = false) -> void;

// An announcement of the administrators, or a message of theirs to the player: shown until it is closed, or its time
// is over. The client is told an announcement at every login while it lasts: one that the player has closed isn't
// shown again (its ID is kept in the local storage).
inline constexpr auto DismissedAnnouncementKey = std::string_view{"dismissed_announcement"};

auto handleAnnouncement(const Message& msg) -> void
{
    const auto announcement = makeMethod<Announcement>(msg);
    if (not announcement) { return; }
    auto& window = ctx().announcementWindow;
    PREF_D("id: {}, kind: {}", announcement->id(), AnnouncementKind_Name(announcement->kind()));
    // taken away by the administrators
    if (std::empty(announcement->text())) {
        if (window.id == announcement->id()) { window.clear(); }
        return;
    }
    const auto isForEveryone = announcement->kind() == AnnouncementKind::ANNOUNCEMENT_ALL;
    if (isForEveryone and loadFromLocalStorage(DismissedAnnouncementKey) == std::to_string(announcement->id())) {
        return;
    }
    window.clear();
    window.id = announcement->id();
    window.setText(announcement->text());
    window.kind = announcement->kind();
    window.isLoginNotice = false; // in a session
    window.visibleUntil
        = announcement->seconds_left() > 0 ? ctx().window.GetTime() + announcement->seconds_left() : 0.0;
}

// The player has read it: an announcement isn't shown again
auto dismissAnnouncement() -> void
{
    auto& window = ctx().announcementWindow;
    if (window.kind == AnnouncementKind::ANNOUNCEMENT_ALL) {
        saveToLocalStorage(DismissedAnnouncementKey, std::to_string(window.id));
    }
    window.clear();
}

// An administrator has ended the session: the player is logged out, and the login window tells why. A player who is
// kicked or suspended keeps the token, which the server hasn't revoked; one who is logged out everywhere or whose
// account is deleted has none. The server closes the connection right after this: the client doesn't come back.
auto handleSessionEnded(const Message& msg) -> void
{
    const auto notice = makeMethod<SessionEnded>(msg);
    if (not notice) { return; }
    PREF_I("reason: {}", SessionEndReason_Name(notice->reason()));
    const auto reason = notice->reason();
    const auto keepsToken = reason == SessionEndReason::SESSION_KICKED or reason == SessionEndReason::SESSION_BANNED;
    forgetSession("Session ended", keepsToken);
    if (reason == SessionEndReason::SESSION_BANNED) {
        failLogin(GameText::AccountSuspended, banDetail(notice->ban()));
    } else if (reason == SessionEndReason::SESSION_LOGGED_OUT) {
        failLogin(GameText::LoggedOutByAdmin);
    } else if (reason == SessionEndReason::SESSION_ACCOUNT_DELETED) {
        failLogin(GameText::AccountDeletedByAdmin);
    } else {
        failLogin(GameText::KickedByAdmin, std::string{notice->text()});
    }
}

// The account is deleted: the player is logged out and the login window tells so. Otherwise the window of the
// deletion tells why it isn't.
auto handleDeleteAccountResponse(const Message& msg) -> void
{
    const auto response = makeMethod<DeleteAccountResponse>(msg);
    if (not response) { return; }
    const auto error = response->error();
    PREF_I("error: {}", DeleteAccountError_Name(error));
    auto& window = ctx().deleteAccountWindow;
    window.isPending = false;
    if (error == DeleteAccountError::DELETE_ACCOUNT_OK) {
        forgetSession("Account deleted");
        ctx().loginNotice = GameText::AccountDeleted;
        return;
    }
    if (error == DeleteAccountError::DELETE_ACCOUNT_WRONG_PASSWORD) {
        window.error = GameText::WrongPassword;
        return;
    }
    if (error == DeleteAccountError::DELETE_ACCOUNT_IN_GAME) {
        window.error = GameText::FinishTheGameFirst;
        return;
    }
    // the server has let the connection go: the player has left the table, the account may be there still
    forgetSession("Account not deleted");
    ctx().loginError = GameText::AccountNotDeleted;
}

// Make the picture round, with a smooth edge and mipmaps: it is usually drawn smaller than it is.
[[nodiscard]] auto makeAvatarTexture(::Image& image) -> std::optional<r::Texture>
{
    if (image.data == nullptr or image.width <= 0 or image.height <= 0) { return std::nullopt; }
    ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    const auto pixels = std::span{
        static_cast<unsigned char*>(image.data), static_cast<std::size_t>(image.width * image.height) * 4uz};
    const auto radius = static_cast<float>(std::min(image.width, image.height)) * 0.5f;
    const auto center = r::Vector2{static_cast<float>(image.width) * 0.5f, static_cast<float>(image.height) * 0.5f};
    for (auto y = 0; y < image.height; ++y) {
        for (auto x = 0; x < image.width; ++x) {
            const auto distance
                = std::hypot(static_cast<float>(x) + 0.5f - center.x, static_cast<float>(y) + 0.5f - center.y);
            const auto coverage = std::clamp(radius - distance + 0.5f, 0.f, 1.f);
            auto& alpha = pixels[static_cast<std::size_t>(y * image.width + x) * 4uz + 3uz];
            alpha = static_cast<unsigned char>(static_cast<float>(alpha) * coverage);
        }
    }
    auto texture = r::Texture{LoadTextureFromImage(image)};
    texture.GenMipmaps();
    texture.SetFilter(TEXTURE_FILTER_TRILINEAR);
    return texture;
}

// Player pictures arrive from the server as PNGs.
[[nodiscard]] auto makeAvatarTexture(const std::string_view png) -> std::optional<r::Texture>
{
    if (std::empty(png)) { return std::nullopt; }
    auto image = LoadImageFromMemory(
        ".png", reinterpret_cast<const unsigned char*>(std::data(png)), static_cast<int>(std::size(png)));
    auto _ = gsl::finally([&] { UnloadImage(image); });
    return makeAvatarTexture(image);
}

// The picture of the player of this version, when the client has it. One it doesn't have is asked for (with the next
// `requestAvatars`); meanwhile the one it had is drawn, if any. None for version 0: the player has no picture.
[[nodiscard]] auto avatarOf(const PlayerId& playerId, const AvatarVersion version) -> const r::Texture*
{
    if (version == 0) { return nullptr; }
    const auto it = ctx().avatars.find(playerId);
    if (it == std::end(ctx().avatars) or it->second.version != version) {
        ctx().wantedAvatars.insert_or_assign(playerId, version);
    }
    if (it == std::end(ctx().avatars) or not it->second.texture) { return nullptr; }
    return &*it->second.texture;
}

[[nodiscard]] auto loadBotAvatar(const std::string& path) -> std::optional<r::Texture>
{
    auto image = LoadImage(path.c_str());
    auto _ = gsl::finally([&] { UnloadImage(image); });
    const auto side = std::min(image.width, image.height);
    if (image.data == nullptr or side <= 0) {
        PREF_W("Could not load bot avatar: {}", path);
        return std::nullopt;
    }
    ImageCrop(
        &image,
        {static_cast<float>((image.width - side) / 2),
         static_cast<float>((image.height - side) / 2),
         static_cast<float>(side),
         static_cast<float>(side)});
    ImageResize(&image, AvatarSize, AvatarSize);
    return makeAvatarTexture(image);
}

[[nodiscard]] auto playerAvatarOf(const Player& player) -> const r::Texture*
{
    if (not player.isBot) { return avatarOf(player.id, player.avatarVersion); }
    if (player.id == "bot-1") { // Dealina
        static const auto picture = loadBotAvatar("resources/avatars/Girl_with_a_Pearl_Earring.jpg");
        return picture ? &*picture : nullptr;
    }
    if (player.id == "bot-2") { // Vistera
        static const auto picture = loadBotAvatar("resources/avatars/Boy_in_a_Turban_holding_a_Nosegay.jpg");
        return picture ? &*picture : nullptr;
    }
    return nullptr;
}

// A picture of a player, round, in the rectangle (a square)
auto drawAvatar(const r::Texture& texture, const r::Rectangle& dest, const r::Color tint = WHITE) -> void
{
    texture.Draw(
        r::Rectangle{0.f, 0.f, static_cast<float>(texture.width), static_cast<float>(texture.height)},
        dest,
        r::Vector2{0.f, 0.f},
        0.f,
        tint);
}

// The client keeps the pictures it is given, with their versions
auto handleAvatars(const Message& msg) -> void
{
    const auto avatars = makeMethod<Avatars>(msg);
    if (not avatars) { return; }
    for (const auto& avatar : avatars->avatars()) {
        auto playerId = PlayerId{avatar.player_id()};
        PREF_DD(playerId, avatar.version(), std::size(avatar.image()));
        ctx().requestedAvatars.erase(playerId);
        auto texture = makeAvatarTexture(avatar.image());
        if (avatar.version() != 0 and not texture) { PREF_W("error: not a picture, {}", PREF_V(playerId)); }
        ctx().avatars.insert_or_assign(
            std::move(playerId), AvatarTexture{.version = avatar.version(), .texture = std::move(texture)});
    }
}

// A player at the table has a new name or a new picture: so do the friends of the list
auto handlePlayerUpdated(const Message& msg) -> void
{
    const auto updated = makeMethod<PlayerUpdated>(msg);
    if (not updated) { return; }
    const auto playerId = PlayerId{updated->player_id()};
    PREF_DD(playerId, updated->player_name(), updated->avatar_version());
    if (const auto it = ctx().players.find(playerId); it != std::end(ctx().players)) {
        it->second.name = PlayerName{updated->player_name()};
        it->second.avatarVersion = updated->avatar_version();
    }
    // an administrator may have renamed the player: the new name is the one they log in with
    if (playerId == ctx().myPlayerId and updated->player_name() != ctx().myPlayerName) {
        ctx().myPlayerName = PlayerName{updated->player_name()};
        saveToLocalStoragePlayerName();
    }
    for (auto& f : ctx().friendsPanel.friends | rv::filter([&](const FriendEntry& f) { return f.id == playerId; })) {
        f.name = PlayerName{updated->player_name()};
        f.avatarVersion = updated->avatar_version();
    }
}

// The player has a new name: it is the one they log in with
auto handleChangeNameResponse(const Message& msg) -> void
{
    const auto response = makeMethod<ChangeNameResponse>(msg);
    if (not response) { return; }
    const auto error = response->error();
    PREF_I("error: {}", ChangeNameError_Name(error));
    auto& window = ctx().profileWindow;
    window.isNamePending = false;
    window.nameNotice = std::invoke([&] -> ProfileNotice {
        using enum ChangeNameError;
        if (error == CHANGE_NAME_OK) { return {GameText::NameChanged, false}; }
        if (error == CHANGE_NAME_INVALID_NAME) { return {GameText::NameRules, true}; }
        if (error == CHANGE_NAME_NAME_TAKEN) { return {GameText::NameIsTaken, true}; }
        if (error == CHANGE_NAME_PASSWORD_IS_NAME) { return {GameText::PasswordIsName, true}; }
        if (error == CHANGE_NAME_IN_GAME) { return {GameText::FinishTheGameFirst, true}; }
        return {GameText::ProfileNotChanged, true};
    });
    if (error != ChangeNameError::CHANGE_NAME_OK) { return; }
    ctx().myPlayerName = PlayerName{response->player_name()};
    saveToLocalStoragePlayerName();
    if (const auto it = ctx().players.find(ctx().myPlayerId); it != std::end(ctx().players)) {
        it->second.name = ctx().myPlayerName;
    }
    window.newName.set(ctx().myPlayerName);
}

// The player has a new password and a new token: every other one is revoked, this connection's is kept
auto handleChangePasswordResponse(const Message& msg) -> void
{
    const auto response = makeMethod<ChangePasswordResponse>(msg);
    if (not response) { return; }
    const auto error = response->error();
    PREF_I("error: {}", ChangePasswordError_Name(error));
    auto& window = ctx().profileWindow;
    window.isPasswordPending = false;
    window.passwordNotice = std::invoke([&] -> ProfileNotice {
        using enum ChangePasswordError;
        if (error == CHANGE_PASSWORD_OK) { return {GameText::PasswordChanged, false}; }
        if (error == CHANGE_PASSWORD_WRONG_PASSWORD) { return {GameText::WrongPassword, true}; }
        if (error == CHANGE_PASSWORD_INVALID_PASSWORD) { return {GameText::PasswordRules, true}; }
        if (error == CHANGE_PASSWORD_PASSWORD_IS_NAME) { return {GameText::PasswordIsName, true}; }
        return {GameText::ProfileNotChanged, true};
    });
    if (error != ChangePasswordError::CHANGE_PASSWORD_OK) { return; }
    ctx().authToken = std::string{response->auth_token()};
    saveToLocalStorageAuthToken();
    saveSessionCookies();
    storePasswordCredential(ctx().myPlayerName, window.newPassword.text);
    for (auto* field : {&window.currentPassword, &window.newPassword, &window.confirmation}) { field->wipe(); }
}

// Whether the player is in the ladder of the others, asked for or just changed: the switch of the profile shows it
auto handleLadderVisibility(const Message& msg) -> void
{
    const auto visibility = makeMethod<LadderVisibility>(msg);
    if (not visibility) { return; }
    PREF_I("hidden: {}", visibility->hidden());
    auto& window = ctx().profileWindow;
    window.isLadderPending = false;
    if (window.isVisible) { window.isShownInLadder = not visibility->hidden(); }
}

// The player's picture is taken (or removed): it is the one sent, the client doesn't ask for it
auto handleSetAvatarResponse(const Message& msg) -> void
{
    const auto response = makeMethod<SetAvatarResponse>(msg);
    if (not response) { return; }
    const auto error = response->error();
    const auto version = response->avatar_version();
    PREF_I("error: {}, {}", SetAvatarError_Name(error), PREF_V(version));
    auto& window = ctx().profileWindow;
    window.isAvatarPending = false;
    const auto image = std::exchange(window.avatarImage, {});
    if (error == SetAvatarError::SET_AVATAR_INVALID_IMAGE) {
        window.avatarNotice = {GameText::InvalidImage, true};
        return;
    }
    if (error != SetAvatarError::SET_AVATAR_OK) {
        window.avatarNotice = {GameText::ProfileNotChanged, true};
        return;
    }
    window.avatarNotice = {version != 0 ? GameText::AvatarChanged : GameText::AvatarRemoved, false};
    if (const auto it = ctx().players.find(ctx().myPlayerId); it != std::end(ctx().players)) {
        it->second.avatarVersion = version;
    }
    ctx().requestedAvatars.erase(ctx().myPlayerId);
    ctx().avatars.insert_or_assign(
        ctx().myPlayerId, AvatarTexture{.version = version, .texture = makeAvatarTexture(version != 0 ? image : "")});
}

// The server didn't make the user
auto handleSignUpResponse(const Message& msg) -> void
{
    const auto signUpResponse = makeMethod<SignUpResponse>(msg);
    if (not signUpResponse) { return; }
    const auto error = signUpResponse->error();
    PREF_W("error: {}", SignUpError_Name(error));
    if (error == SignUpError::SIGN_UP_NAME_TAKEN) { return failSignUp(GameText::NameIsTaken); }
    if (error == SignUpError::SIGN_UP_INVALID_NAME) { return failSignUp(GameText::NameRules); }
    if (error == SignUpError::SIGN_UP_INVALID_PASSWORD) { return failSignUp(GameText::PasswordRules); }
    if (error == SignUpError::SIGN_UP_PASSWORD_IS_NAME) { return failSignUp(GameText::PasswordIsName); }
    if (error == SignUpError::SIGN_UP_MAINTENANCE) { return failSignUp(GameText::ServerMaintenance); }
    failSignUp(GameText::SignUpFailed);
}

[[nodiscard]] auto isReadyCheckSucceeded() -> bool
{
    return rng::all_of(players(), [](const Player& player) {
        return not ctx().isLivePlayer(player.id) or player.readyCheckState == ReadyCheckState::ACCEPTED;
    });
}

auto resetReadyCheck() -> void
{
    ctx().readyCheckRound = 0;
    for (auto& player : players()) { player.readyCheckState = ReadyCheckState::NOT_REQUESTED; }
}

// Nobody has asked when it is the server that does, for the players of a match: nobody is ready yet then
auto startReadyCheck(const PlayerId& playerId) -> void
{
    ctx().startGameButton.isVisible = false;
    resetReadyCheck();
    if (not std::empty(playerId)) { ctx().player(playerId).readyCheckState = ReadyCheckState::ACCEPTED; }
    if (playerId == ctx().myPlayerId) {
        playSound(ctx().sound.readyCheckRequested);
    } else {
        playSound(ctx().sound.readyCheckReceived);
    }
}

auto whenReadyCheckDeclined(const PlayerId& playerId) -> void
{
    if (ctx().player(playerId).readyCheckState != ReadyCheckState::DECLINED) { return; }
    ctx().startGameButton.isVisible = true;
    ctx().readyCheckPopUp.isVisible = false;
    stopSound(ctx().sound.readyCheckAccepted);
    stopSound(ctx().sound.readyCheckReceived);
    stopSound(ctx().sound.readyCheckRequested);
    playSound(ctx().sound.readyCheckDeclined);
}

auto readyCheckSucceeded() -> void
{
    assert(not ctx().startGameButton.isVisible);
    assert(not ctx().readyCheckPopUp.isVisible);
    stopSound(ctx().sound.readyCheckAccepted);
    stopSound(ctx().sound.readyCheckReceived);
    stopSound(ctx().sound.readyCheckRequested);
    playSound(ctx().sound.readyCheckSucceeded);
}

[[nodiscard]] auto isReadyCheckAccepted(const PlayerId& playerId) -> bool
{ return ctx().player(playerId).readyCheckState == ReadyCheckState::ACCEPTED; }

auto evaluateReadyCheck(const PlayerId& playerId) -> void
{
    if (isReadyCheckSucceeded()) {
        readyCheckSucceeded();
    } else if (
        isReadyCheckAccepted(playerId)
        and (ctx().sound.readyCheckReceived and not ctx().sound.readyCheckReceived->IsPlaying())) {
        playSound(ctx().sound.readyCheckAccepted);
    } else {
        whenReadyCheckDeclined(playerId);
    }
}

auto whenOfferDeclined(const PlayerId& playerId) -> void
{
    if (ctx().player(playerId).offer != Offer::OFFER_DECLINED) { return; }
    if (ctx().offerPopUp.requesterId != playerId) {
        if (const auto it = ctx().players.find(ctx().offerPopUp.requesterId); it != ctx().players.end()) {
            it->second.offer = Offer::NO_OFFER;
        }
    }
    ctx().offerPopUp = {};
}

auto handleReadyCheck(const Message& msg) -> void
{
    const auto readyCheck = makeMethod<ReadyCheck>(msg);
    if (not readyCheck or isPractice()) { return; }
    const auto playerId = std::string{readyCheck->player_id()};
    PREF_D("{}, state: {}", PREF_V(playerId), ReadyCheckState_Name(readyCheck->state()));
    if (readyCheck->state() == ReadyCheckState::REQUESTED) {
        if (not std::empty(playerId) and not ctx().isLivePlayer(playerId)) { return; }
        if (ctx().livePartySize() == MaxPlayers and readyCheck->round_id() == 0) { return; }
        if (readyCheck->round_id() != 0 and readyCheck->round_id() <= ctx().readyCheckHighWater) { return; }
        if (readyCheck->round_id() != 0) { ctx().readyCheckHighWater = readyCheck->round_id(); }
        ctx().readyCheckPopUp.isVisible = playerId != ctx().myPlayerId;
        startReadyCheck(playerId);
        ctx().readyCheckRound = readyCheck->round_id();
        return;
    }
    if (not ctx().isLivePlayer(playerId)) { return; }
    if (readyCheck->round_id() != 0 and readyCheck->round_id() != ctx().readyCheckRound) { return; }
    if (ctx().livePartySize() == MaxPlayers
        and (ctx().readyCheckRound == 0 or readyCheck->round_id() != ctx().readyCheckRound)) {
        return;
    }
    if (playerId == ctx().myPlayerId and readyCheck->state() == ReadyCheckState::ACCEPTED) {
        ctx().readyCheckPopUp.isVisible = false;
    }
    ctx().player(playerId).readyCheckState = readyCheck->state();
    evaluateReadyCheck(playerId);
}

auto handleAuthResponse(const Message& msg) -> void
{
    const auto authResponse = makeMethod<AuthResponse>(msg);
    if (not authResponse) { return; }
    // the token is right, the terms of use aren't accepted yet: as with the password (`handleLoginResponse`)
    if (authResponse->terms_required()) {
        PREF_DI(authResponse->error());
        ctx().loginTerms = LoginTerms{.isVisible = true, .window = {}};
        return;
    }
    if (const auto& error = authResponse->error(); not std::empty(error)) {
        PREF_DW(error);
        ctx().isLoginInProgress = false;
        // a suspended player keeps the token: it works again when the ban ends
        if (error == "banned") {
            failLogin(GameText::AccountSuspended, authResponse->has_ban() ? banDetail(authResponse->ban()) : "");
            return;
        }
        // nor is it of the player that the server lets nobody in for a while
        if (error == "maintenance") {
            failLogin(GameText::ServerMaintenance, std::string{authResponse->maintenance()});
            return;
        }
        // a token that is no longer valid is not the player's mistake: they log in with the password
        failLogin(error == "server is full" ? GameText::ServerIsFull : GameText::None);
        ctx().myPlayerId.clear();
        ctx().authToken.clear();
        removeFromLocalStoragePlayerId();
        removeFromLocalStorageAuthToken();
        removeSessionCookies();
        return;
    }
    ctx().stage = authResponse->stage();
    if (ctx().stage != GameStage::UNKNOWN) {
        ctx().isGameStarted = true;
    } else {
        clearGamePause();
    }
    ctx().myPlayerName = std::string{authResponse->player_name()};
    PREF_D("playerName: {}, stage: {}", ctx().myPlayerName, GameStage_Name(ctx().stage));
    saveToLocalStoragePlayerName();
    saveSessionCookies();
    ctx().isLoginPending = false;
    ctx().loginError = GameText::None;
    ctx().loginNotice = GameText::None;
    finishLogin(*authResponse);
}

auto handlePlayerConnectionChanged(const Message& msg) -> void
{
    const auto change = makeMethod<PlayerConnectionChanged>(msg);
    if (not change) { return; }
    if (const auto it = ctx().players.find(PlayerId{change->player_id()}); it != ctx().players.end()) {
        setPlayerConnection(it->second, *change);
    }
}

// Remove seats that were kept for the results screen.
auto removeDepartedPlayers() -> void
{
    for (const auto& playerId : std::exchange(ctx().departedPlayers, {})) {
        ctx().players.erase(playerId);
        std::erase(ctx().tableOrder, playerId);
    }
}

auto handlePlayerJoined(const Message& msg) -> void
{
    auto playerJoined = makeMethod<PlayerJoined>(msg);
    if (not playerJoined) { return; }
    auto playerId = std::string{playerJoined->player_id()};
    auto playerName = std::string{playerJoined->player_name()};
    PREF_DD(playerId, playerName);
    auto player = Player{playerId, std::move(playerName)};
    player.subscription = playerJoined->subscription();
    player.avatarVersion = playerJoined->avatar_version();
    if (ctx().ladderMmr.contains(playerId)) { player.totalMmr = ctx().ladderMmr.at(playerId); }
    if (ctx().ladderAwards.contains(playerId)) { player.awards = ctx().ladderAwards.at(playerId); }
    ctx().friendsPanel.invited.erase(playerId);
    const auto wasDeparted = rng::contains(ctx().departedPlayers, playerId);
    std::erase(ctx().departedPlayers, playerId);
    if (wasDeparted and ctx().isGameStarted) {
        // Keep the identity and game data shown in the results, but admit the returning seat.
        auto& existing = ctx().players.at(playerId);
        existing.subscription = player.subscription;
        existing.avatarVersion = player.avatarVersion;
        existing.readyCheckState = ReadyCheckState::NOT_REQUESTED;
    } else {
        ctx().players.insert_or_assign(std::move(playerId), std::move(player));
    }
    if (not ctx().isGameStarted and ctx().partyKind == PartyKind::PARTY) {
        ctx().readyCheckPopUp.isVisible = false;
        resetReadyCheck();
    }
    // the server asks the players of a match itself
    if (not ctx().isGameStarted and ctx().canStartGame() and ctx().partyKind == PartyKind::PARTY) {
        ctx().startGameButton.isVisible = true;
    }
    syncAudioPeers();
}

auto handlePlayerLeft(const Message& msg) -> void
{
    const auto playerLeft = makeMethod<PlayerLeft>(msg);
    if (not playerLeft) { return; }
    if (not ctx().isGameOver) { clearGamePause(); }
    ctx().gameInput = {};
    const auto playerId = std::string{playerLeft->player_id()};
    PREF_DD(playerId);
    // The one who left a game is told so too (with what it costs them), and their next table tells them the rest
    if (playerId == ctx().myPlayerId) {
        ctx().sound.withoutTableSounds();
        if (isPractice()) { return; }
        ctx().gameOverWindow
            = {.isVisible = true,
               .reason = GameOverWindow::Reason::Abandoned,
               .playerId = playerId,
               .playerName = ctx().myPlayer().name,
               .penalty = playerLeft->mmr_penalty(),
               .bonus = playerLeft->mmr_bonus(),
               .rect = {}};
        return;
    }
    // Keep all three seats for the results, but only a departure before DealFinished is an abandonment.
    const auto keepsSeatForResults = ctx().isGameStarted and ctx().players.contains(playerId);
    if (keepsSeatForResults and not ctx().isGameOver) {
        ctx().gameOverWindow
            = {.isVisible = true,
               .reason = GameOverWindow::Reason::Abandoned,
               .playerId = playerId,
               .playerName = ctx().player(playerId).name,
               .penalty = playerLeft->mmr_penalty(),
               .bonus = playerLeft->mmr_bonus(),
               .rect = {}};
    }
    // The cached snapshot may still place the departing player at this table.
    for (auto& f : ctx().friendsPanel.friends) {
        if (f.id == playerId and f.partyId != 0 and f.partyId == ctx().friendsPanel.viewerTableId) {
            f.partySize = 1;
            f.partyId = 0;
            f.partyBotCount = 0;
        }
    }
    if (keepsSeatForResults) {
        if (not rng::contains(ctx().departedPlayers, playerId)) { ctx().departedPlayers.push_back(playerId); }
    } else {
        ctx().players.erase(playerId);
        std::erase(ctx().tableOrder, playerId);
    }
    // ask again when enough players remain
    ctx().startGameButton.isVisible
        = ctx().canStartGame() and ctx().partyKind == PartyKind::PARTY and not ctx().isGameStarted;
    ctx().readyCheckPopUp.isVisible = false;
    resetReadyCheck();
    syncAudioPeers();
}

auto showPartyNotice(PartyNoticeText text, const GameText title = GameText::PARTY) -> void
{
    static constexpr auto ShownFor = 4.0; // seconds
    if (const auto* plain = std::get_if<std::string>(&text)) {
        PREF_D("{}", *plain);
    } else {
        const auto& named = std::get<PlayerNoticeText>(text);
        PREF_D("{}", fmt::format(fmt::runtime(ctx().localizeText(named.format)), named.name));
    }
    auto& popUp = ctx().partyPopUp;
    popUp.notice
        = {.text = std::move(text),
           .visibleUntil = ctx().window.GetTime() + ShownFor,
           .title = title,
           .itemId = ++popUp.latestItem};
}

auto showFriendsNotice(PartyNoticeText text) -> void
{ showPartyNotice(std::move(text), GameText::FRIENDS); }

auto showMaintenanceNotice(const std::string_view message) -> void
{
    auto& window = ctx().announcementWindow;
    window.clear();
    const auto notice = ctx().localizeText(GameText::NoGamesDuringMaintenance);
    window.setText(std::empty(message) ? notice : fmt::format("{}\n{}", notice, message));
    window.kind = AnnouncementKind::ANNOUNCEMENT_MESSAGE;
    window.title = GameText::MaintenanceTitle;
    window.isLoginNotice = false;
    if (window.isVisible()) { raiseWindow(WindowId::Announcement); }
}

// What the server says when a player can't be invited or a table can't be changed, in the language of the player
[[nodiscard]] auto localizePartyError(const std::string_view error) -> std::string
{
    if (error == "party is full") { return ctx().localizeText(GameText::PartyIsFull); }
    if (error == "the game is on") { return ctx().localizeText(GameText::GameIsOn); }
    if (error == "player is offline") { return ctx().localizeText(GameText::PlayerIsOffline); }
    if (error == "player is busy") { return ctx().localizeText(GameText::PlayerIsBusy); }
    if (error == "invitation expired") { return ctx().localizeText(GameText::InvitationExpired); }
    if (error == "server is full") { return ctx().localizeText(GameText::ServerIsFull); }
    if (error == "server is under maintenance") { return ctx().localizeText(GameText::NoGamesDuringMaintenance); }
    return std::string{error};
}

// A seat is free in another match: a player who waits for one looks again. The server decides whether they go.
auto handleFindMatch(const Message&) -> void
{
    if (ctx().partyKind != PartyKind::MATCH or ctx().isPartyFull()) { return; }
    PREF_D("retry");
    sendFindMatch(true);
}

// After a match or legacy solo practice, the server tells the players to leave. A bot party returns without this
// request, via PartyState.
auto handleLeaveParty(const Message&) -> void
{
    if (isPractice()) {
        ctx().practiceReplay.legacyLeaveRequested = true;
        if (not ctx().isGameStarted or ctx().practiceReplay.lobbyDismissed) { sendLeaveParty(); }
        return;
    }
    if (ctx().partyKind != PartyKind::MATCH) { return; }
    PREF_DD(ctx().isGameStarted);
    if (ctx().isGameStarted) {
        ctx().leavesMatch = true;
        return;
    }
    ctx().leavesMatch = false;
    sendLeaveParty();
}

auto handleFriendsRequest(const Message&) -> void
{
    if (ctx().isLoggedIn) { sendFriendsRequest(); }
}

// A request has come, or the player whom the player has asked has accepted: told outside a game, not of what the list
// had before it came for the first time since the login
auto noticeFriendRequests(
    const std::vector<PendingFriendRequest>& oldIncoming, const std::vector<PendingFriendRequest>& oldOutgoing) -> void
{
    const auto& panel = ctx().friendsPanel;
    for (const auto& request : panel.incoming) {
        if (rng::contains(oldIncoming, request.id, &PendingFriendRequest::id)) { continue; }
        showFriendsNotice(PlayerNoticeText{GameText::WantsToBeFriends, request.name});
    }
    for (const auto& request : oldOutgoing) {
        const auto friendEntry = rng::find(panel.friends, request.id, &FriendEntry::id);
        if (friendEntry == std::end(panel.friends)) { continue; }
        showFriendsNotice(PlayerNoticeText{GameText::AcceptedFriendRequest, friendEntry->name});
    }
}

auto handleFriends(const Message& msg) -> void
{
    const auto friends = makeMethod<Friends>(msg);
    if (not friends) { return; }
    auto& panel = ctx().friendsPanel;
    const auto hadSnapshot = std::exchange(panel.hasSnapshot, true);
    auto oldIncoming = std::exchange(panel.incoming, {});
    auto oldOutgoing = std::exchange(panel.outgoing, {});
    const auto byName = [](const PendingFriendRequest& lhs, const PendingFriendRequest& rhs) {
        return std::tie(lhs.name, lhs.id) < std::tie(rhs.name, rhs.id);
    };
    for (const auto& request : friends->incoming()) {
        panel.incoming.push_back(
            {.id = PlayerId{request.player_id()},
             .name = PlayerName{request.player_name()},
             .avatarVersion = request.avatar_version()});
    }
    for (const auto& request : friends->outgoing()) {
        panel.outgoing.push_back(
            {.id = PlayerId{request.player_id()},
             .name = PlayerName{request.player_name()},
             .avatarVersion = request.avatar_version()});
    }
    rng::sort(panel.incoming, byName);
    rng::sort(panel.outgoing, byName);
    panel.viewerTableId = friends->viewer_table_id();
    const auto oldFriends = std::exchange(panel.friends, {});
    for (const auto& f : friends->friends()) {
        panel.friends.push_back(
            {.id = PlayerId{f.player_id()},
             .name = PlayerName{f.player_name()},
             .status = f.status(),
             .partySize = f.party_size(),
             .partyId = f.party_id(),
             .avatarVersion = f.avatar_version(),
             .lastSeenAgo = f.status() == FriendStatus::OFFLINE and f.has_last_seen_ago_seconds()
                 ? std::optional{f.last_seen_ago_seconds()}
                 : std::nullopt,
             .partyBotCount = f.party_bot_count(),
             .isInPractice = f.in_practice()});
    }
    // online first, then by the name
    rng::sort(panel.friends, [](const FriendEntry& lhs, const FriendEntry& rhs) {
        return lhs.isOnline() == rhs.isOnline() ? lhs.name < rhs.name : lhs.isOnline();
    });
    // Keep each party together, even when a friend in it loses their connection. Its first friend sets its order.
    // The friends at the player's own table come first. Zero is an unknown party (older servers).
    auto partyKeys = std::map<std::uint64_t, std::pair<bool, PlayerName>>{};
    for (const auto& f : panel.friends) {
        if (f.partyId != 0 and f.partySize > 1) { partyKeys.try_emplace(f.partyId, not f.isOnline(), f.name); }
    }
    rng::stable_sort(panel.friends, {}, [&](const FriendEntry& f) {
        if (f.partyId != 0 and f.partySize > 1) {
            const auto& [isAway, name] = partyKeys.at(f.partyId);
            return std::tuple{f.partyId != panel.viewerTableId, isAway, std::string_view{name}, f.partyId};
        }
        return std::tuple{true, not f.isOnline(), std::string_view{f.name}, std::uint64_t{0}};
    });
    // The server drops join requests when either side disconnects. Direct invitations wait until the friend is offline.
    std::erase_if(panel.invited, [&](const auto& entry) {
        const auto f = rng::find(panel.friends, entry.first, &FriendEntry::id);
        return f == std::end(panel.friends)
            or f->status == FriendStatus::OFFLINE
            or (f->status == FriendStatus::DISCONNECTED and entry.second.kind == PartyInviteKind::JOIN_REQUEST);
    });
    std::erase_if(ctx().partyPopUp.invitations, [&](const PartyInvitation& item) {
        if (item.kind != PartyInviteKind::JOIN_REQUEST) { return false; }
        const auto before = rng::find(oldFriends, item.fromId, &FriendEntry::id);
        const auto after = rng::find(panel.friends, item.fromId, &FriendEntry::id);
        return before != std::end(oldFriends)
            and before->isOnline()
            and (after == std::end(panel.friends) or not after->isOnline());
    });
    if (hadSnapshot and not ctx().isGameStarted) { noticeFriendRequests(oldIncoming, oldOutgoing); }
}

// What a user is to the player: of the list of the friends, which the server tells again whenever it changes
[[nodiscard]] auto relationTo(const PlayerIdView playerId) -> UserRelation
{
    const auto& panel = ctx().friendsPanel;
    if (rng::any_of(panel.friends, [&](const FriendEntry& f) { return f.id == playerId; })) {
        return UserRelation::RELATION_FRIEND;
    }
    const auto isOf = [&](const PendingFriendRequest& request) { return request.id == playerId; };
    if (rng::any_of(panel.outgoing, isOf)) { return UserRelation::RELATION_REQUEST_SENT; }
    if (rng::any_of(panel.incoming, isOf)) { return UserRelation::RELATION_REQUEST_RECEIVED; }
    return UserRelation::RELATION_NONE;
}

// The users found by the latest query of the window of FIND FRIENDS; the results of an older one are late
auto handleSearchUsersResult(const Message& msg) -> void
{
    const auto result = makeMethod<SearchUsersResult>(msg);
    if (not result) { return; }
    auto& window = ctx().findFriendsWindow;
    if (not window.isVisible or result->query() != window.sentQuery) { return; }
    PREF_D("query: {}, found: {}", result->query(), result->users_size());
    auto users = std::vector<FoundUserEntry>{};
    for (const auto& user : result->users()) {
        users.push_back(
            {.id = PlayerId{user.player_id()},
             .name = PlayerName{user.player_name()},
             .relation = user.relation(),
             .avatarVersion = user.avatar_version()});
    }
    window.results = std::move(users);
    window.firstRow = 0;
    window.clearRequestMotion();
}

// What came of a friend request: it waits for the answer, the two are friends at once (the other one had asked), or
// it isn't sent and the player is told why
auto handleFriendRequestResponse(const Message& msg) -> void
{
    const auto response = makeMethod<FriendRequestResponse>(msg);
    if (not response) { return; }
    const auto toId = PlayerId{response->to_player_id()};
    const auto error = response->error();
    PREF_D("{}, error: {}", PREF_V(toId), FriendRequestError_Name(error));
    if (error == FriendRequestError::FRIEND_REQUEST_OK or error == FriendRequestError::FRIEND_REQUEST_ALREADY_SENT) {
        return; // waits for the answer, as it is shown
    }
    auto& panel = ctx().friendsPanel;
    const auto name = std::invoke([&] -> PlayerName {
        if (error != FriendRequestError::FRIEND_REQUEST_ACCEPTED) { return {}; }
        if (const auto it = rng::find(panel.outgoing, toId, &PendingFriendRequest::id);
            it != std::end(panel.outgoing)) {
            return it->name;
        }
        if (const auto it = rng::find(panel.incoming, toId, &PendingFriendRequest::id);
            it != std::end(panel.incoming)) {
            return it->name;
        }
        if (const auto it = rng::find(panel.friends, toId, &FriendEntry::id); it != std::end(panel.friends)) {
            return it->name;
        }
        return {};
    });
    erasePendingFriendRequest(panel.outgoing, toId);
    erasePendingFriendRequest(panel.incoming, toId);
    if (not panel.hasSnapshot) {
        const auto isFriend = error == FriendRequestError::FRIEND_REQUEST_ACCEPTED
            or error == FriendRequestError::FRIEND_REQUEST_ALREADY_FRIENDS;
        ctx().findFriendsWindow.updateResultRelation(
            toId, isFriend ? UserRelation::RELATION_FRIEND : UserRelation::RELATION_NONE);
    }
    sendFriendsRequest(); // the list as it is now
    const auto text = std::invoke([&] {
        if (error == FriendRequestError::FRIEND_REQUEST_NOT_FOUND) { return GameText::PlayerNotFound; }
        if (error == FriendRequestError::FRIEND_REQUEST_SELF) { return GameText::CantAddYourself; }
        if (error == FriendRequestError::FRIEND_REQUEST_ALREADY_FRIENDS) { return GameText::AlreadyFriends; }
        if (error == FriendRequestError::FRIEND_REQUEST_TOO_MANY) { return GameText::TooManyFriendRequests; }
        return GameText::None;
    });
    // a friend made at once is told outside a game only, as the other news of the friends; what went wrong always
    if (error == FriendRequestError::FRIEND_REQUEST_ACCEPTED) {
        if (not ctx().isGameStarted) {
            if (name.empty()) {
                showFriendsNotice(ctx().localizeText(GameText::NowFriends));
            } else {
                showFriendsNotice(PlayerNoticeText{GameText::NowFriendsWithName, name});
            }
        }
        return;
    }
    if (text != GameText::None) { showFriendsNotice(ctx().localizeText(text)); }
}

auto handlePartyInvite(const Message& msg) -> void
{
    const auto invite = makeMethod<PartyInvite>(msg);
    // a player who plays against bots is only invited: accepting ends that game
    if (not invite or (isPractice() and invite->kind() != PartyInviteKind::INVITE)) { return; }
    auto& popUp = ctx().partyPopUp;
    const auto fromId = PlayerId{invite->from_player_id()};
    const auto kind = invite->kind();
    const auto joinRequestId = invite->join_request_id();
    PREF_DD(fromId);
    // the friend lets the player into their party, as the player has asked: nothing to ask the player about
    if (kind == PartyInviteKind::JOIN_ACCEPTED) {
        auto& pending = ctx().friendsPanel.invited;
        if (const auto it = pending.find(fromId); it != std::end(pending)
            and it->second == FriendsPanel::PartyAction{PartyInviteKind::JOIN_REQUEST, joinRequestId}) {
            sendPartyInviteReply(fromId, PartyInviteState::INVITE_ACCEPTED, joinRequestId);
            pending.erase(it);
            return;
        }
        // A non-legacy acceptance may have crossed a withdrawal. It is not a new invitation.
        if (joinRequestId != 0) { return; }
    }
    auto item = PartyInvitation{
        .fromId = fromId,
        .fromName = PlayerName{invite->from_player_name()},
        .kind = kind,
        .joinRequestId = joinRequestId,
        .itemId = ++popUp.latestItem};
    auto& invitations = popUp.invitations;
    if (const auto it = rng::find_if(
            invitations,
            [&](const PartyInvitation& pending) { return pending.fromId == fromId and pending.kind == kind; });
        it != std::end(invitations)) {
        // The server keeps only the latest request from a friend.
        if (kind == PartyInviteKind::JOIN_REQUEST and it->joinRequestId != joinRequestId) { *it = std::move(item); }
        return;
    }
    invitations.push_back(std::move(item));
}

auto handleCancelPartyInvite(const Message& msg) -> void
{
    const auto cancel = makeMethod<CancelPartyInvite>(msg);
    if (not cancel or cancel->to_player_id() != ctx().myPlayerId) { return; }
    const auto kind = cancel->kind();
    if (kind != PartyInviteKind::INVITE and kind != PartyInviteKind::JOIN_REQUEST) { return; }
    std::erase_if(ctx().partyPopUp.invitations, [&](const PartyInvitation& item) {
        return item.fromId == cancel->from_player_id()
            and item.kind == kind
            and (kind != PartyInviteKind::JOIN_REQUEST or item.joinRequestId == cancel->join_request_id());
    });
}

// The friend has declined the invitation, or it hasn't reached them
auto handlePartyInviteReply(const Message& msg) -> void
{
    const auto reply = makeMethod<PartyInviteReply>(msg);
    if (not reply or isPractice()) { return; }
    const auto friendId = PlayerId{reply->to_player_id()};
    PREF_D("{}, state: {}, error: {}", PREF_V(friendId), PartyInviteState_Name(reply->state()), reply->error());
    auto& panel = ctx().friendsPanel;
    const auto joinRequestId = reply->join_request_id();
    const auto pending = panel.invited.find(friendId);
    if (pending == std::end(panel.invited)) {
        if (joinRequestId != 0) { return; }
    } else {
        const auto action = FriendsPanel::PartyAction{
            joinRequestId == 0 ? PartyInviteKind::INVITE : PartyInviteKind::JOIN_REQUEST, joinRequestId};
        if (pending->second != action) { return; }
        panel.invited.erase(pending);
    }
    if (reply->state() == PartyInviteState::INVITE_DECLINED) {
        const auto it = rng::find(panel.friends, friendId, &FriendEntry::id);
        const auto name = it != std::end(panel.friends) ? it->name : PlayerName{};
        showPartyNotice(PlayerNoticeText{GameText::DeclinedInvitation, name});
    } else if (reply->state() == PartyInviteState::INVITE_FAILED) {
        showPartyNotice(localizePartyError(reply->error()));
    }
}

// The player is at another table now, or their table has become something else. With an error nothing has changed.
auto handlePartyState(const Message& msg) -> void
{
    const auto state = makeMethod<PartyState>(msg);
    if (not state) { return; }
    const auto action = std::exchange(ctx().lobbyAction, Context::LobbyAction::None);
    if (const auto& error = state->error(); not std::empty(error)) {
        PREF_DW(error);
        if (error == "server is under maintenance") {
            showMaintenanceNotice(state->maintenance());
            return;
        }
        if (action == Context::LobbyAction::AddBot) {
            const auto text
                = error == "party is full" ? localizePartyError(error) : ctx().localizeText(GameText::AddBotFailed);
            showPartyNotice(text);
            return;
        }
        if (action == Context::LobbyAction::LeavePractice) {
            showPartyNotice(
                ctx().localizeText(GameText::PracticeLeaveFailed),
                ctx().isGameStarted ? GameText::PracticeLeaveTitle : GameText::PracticeTitle);
            return;
        }
        // The player stays where they were. In a game it is the refusal of ABANDON GAME, or of an invitation accepted
        // during a practice game, told at the table.
        const auto gameTitle = isPractice() ? GameText::PracticeLeaveTitle : GameText::AbandonGameTitle;
        showPartyNotice(localizePartyError(error), ctx().isGameStarted ? gameTitle : GameText::PARTY);
        return;
    }
    ++ctx().gameEpoch; // a new table: nothing waits for the old game anymore
    ctx().sound.withoutDecisionSounds();
    clearGamePause();
    ctx().gameInput = {};
    ctx().practiceReplay = {};
    ctx().leavesMatch = false;
    const auto wasPractice = isPractice();
    PREF_D("kind: {}, players: {}", PartyKind_Name(state->kind()), state->players_size());
    const auto addedBot = ctx().partyKind == PartyKind::PARTY
        and state->kind() == PartyKind::PARTY
        and static_cast<std::size_t>(state->players_size()) == std::size(ctx().players) + 1
        and rng::any_of(state->players(),
                        [&](const auto& p) { return p.bot() and not ctx().players.contains(PlayerId{p.player_id()}); })
        and rng::all_of(ctx().players | rv::keys, [&](const auto& id) {
                              return rng::any_of(state->players(), [&](const auto& p) { return p.player_id() == id; });
                          });
    // Friends at our old table become visible as another party as soon as setParty runs. Update the cached
    // snapshot first, so it doesn't briefly include us while the server's next friends response is in flight.
    if (ctx().partyKind == PartyKind::PARTY and std::size(ctx().players) > 1) {
        const auto oldSize = static_cast<int>(std::size(ctx().players));
        for (auto& f : ctx().friendsPanel.friends) {
            const auto stillTogether
                = rng::any_of(state->players(), [&](const auto& p) { return p.player_id() == f.id; });
            if (ctx().players.contains(f.id) and not stillTogether and f.partySize == oldSize) {
                --f.partySize;
                if (f.partySize <= 1) { f.partyBotCount = 0; }
            }
        }
    }
    // the game the player has left is over for them
    if (ctx().isGameStarted or wasPractice) {
        ctx().sound.stopAllMusic();
        ctx().sound.withoutGameStartSounds();
        ctx().clear();
        ctx().scoreSheet.clear();
        ctx().isGameStarted = false;
    }
    const auto previousHighWater = ctx().readyCheckHighWater;
    setParty(*state);
    // Taking the last seat triggers the ready check immediately. Only sound the search if we have to wait.
    if (action == Context::LobbyAction::FindMatch and ctx().partyKind == PartyKind::MATCH and not ctx().isPartyFull()) {
        playSound(UiSound::FindMatch);
    }
    ctx().isDecisionOddsEnabled = state->decision_odds_enabled();
    if (not ctx().isDecisionOddsEnabled) { clearDecisionOdds(); }
    if (addedBot) { ctx().readyCheckHighWater = previousHighWater; }
    if (isPractice()) {
        // Invitations stay, since accepting one ends the practice game; requests to join the party are gone.
        auto& popUp = ctx().partyPopUp;
        auto invitations = std::exchange(popUp.invitations, {});
        std::erase_if(invitations, [](const PartyInvitation& item) { return item.kind != PartyInviteKind::INVITE; });
        popUp = {.invitations = std::move(invitations), .notice = {}, .latestItem = popUp.latestItem};
        ctx().findFriendsWindow.hide();
        ctx().voiceVolumeMenu.isVisible = false;
        ctx().phrasesMenu.isVisible = false;
        ctx().phrasesMenu.text.clear();
        teardownAudioEngine();
    } else {
        if (wasPractice) { ctx().gameOverWindow = {}; }
        if (voiceAvailable()) {
            if (wasPractice) { initAudioEngine(); }
        } else {
            teardownAudioEngine();
        }
    }
    if (not addedBot) { ctx().friendsPanel.invited.clear(); }
    sendFriendsRequest();
    syncAudioPeers();
}

auto handleTableOrder(const Message& msg) -> void
{
    const auto tableOrder = makeMethod<TableOrder>(msg);
    if (not tableOrder) { return; }
    ctx().tableOrder.clear();
    ctx().tableOrder.reserve(static_cast<std::size_t>(tableOrder->player_id_size()));
    for (const auto& playerId : tableOrder->player_id()) { ctx().tableOrder.push_back(playerId); }
    PREF_D("tableOrder: {}", ctx().tableOrder);
}

[[nodiscard]] auto isGame(const std::string_view b) -> bool
{
    return rng::any_of(players(), [b](const std::string_view bid) { return bid.contains(b); }, &Player::bid);
}

[[nodiscard]] auto isMiser() -> bool
{ return isGame(PREF_MIS); }

[[nodiscard]] auto isTenGame() -> bool
{ return isGame(PREF_TEN); }

auto handleForehand(const Message& msg) -> void
{
    auto forehand = makeMethod<Forehand>(msg);
    if (not forehand) { return; }
    auto playerId = std::string{forehand->player_id()};
    PREF_DD(playerId);
    ctx().forehandId = std::move(playerId);
    if (isDealer(ctx().myPlayerId)) {
        ctx().gamePause.pressedId.reset();
        ctx().phrasesMenu.isVisible = false;
    }
    if (ctx().stage == GameStage::UNKNOWN and isFourPlayerGame()) {
        ctx().leftCardCount = 10;
        ctx().rightCardCount = 10;
        ctx().bottomCardCount = 10;
    }
    if (ctx().isGameStarted and std::exchange(ctx().pendingInitialDeal, false)) { startInitialDealAnimations(); }
}

auto playGameStartedAfterCue(const std::uint64_t epoch, const std::uint64_t soundEpoch) -> void
{
    if (ctx().gameEpoch != epoch
        or ctx().sound.gameStartEpoch != soundEpoch
        or not ctx().isLoggedIn
        or not ctx().isGameStarted
        or not ctx().settingsMenu.soundEffects) {
        return;
    }
    const auto& cue = ctx().sound.gameAboutToStarted;
    if (cue and cue->IsPlaying()) {
        waitFor(50ms, [epoch, soundEpoch] { playGameStartedAfterCue(epoch, soundEpoch); });
    } else {
        playSound(ctx().sound.gameStarted);
    }
}

auto handleDealCards(const Message& msg) -> void
{
    auto dealCards = makeMethod<DealCards>(msg);
    if (not dealCards) { return; }
    if (dealCards->player_id() == ctx().myPlayerId
        and (not ctx().isGameStarted or ctx().isGameOver or ctx().gameOrder.empty())) {
        if (ctx().isGameOver) {
            ++ctx().gameEpoch;
            ctx().sound.stopAllMusic();
            ctx().scoreSheet.clear();
            ctx().gameOverWindow = {};
            ctx().isGameStarted = false;
        }
        removeDepartedPlayers();
        // The next game's order can arrive while the previous results are still on screen.
        ctx().gameOrder.clear();
        ctx().gameOrder = tableSeatOrder();
    }
    ctx().isDealFinished = false;
    const auto playerId = std::string{dealCards->player_id()};
    const auto shouldAnimateHandReveal = not ctx().practiceReplay.awaitingSnapshot
        and playerId != ctx().myPlayerId
        and std::empty(ctx().player(playerId).hand)
        and not dealCards->cards().empty();
    auto& player = std::invoke([&] -> Player& {
        if (playerId == ctx().myPlayerId) {
            if (ctx().isGameStarted) { playSound(ctx().sound.dealCards); }
            ctx().clear();
            ctx().isRestoringDeal = dealCards->reconnect_snapshot();
        }
        return ctx().player(playerId);
    });
    player.hand.clear();
    for (const auto& cardName : dealCards->cards()) { player.hand.emplace_back(&getCard(cardName)); }
    PREF_D("{}, hand: {}", PREF_V(player.id), player.hand | rv::transform(&Card::name));
    player.sortCards();
    const auto shouldAnimateInitialDeal = not ctx().practiceReplay.awaitingSnapshot
        && not(dealCards->reconnect_snapshot() and isFourPlayerGame())
        && playerId == ctx().myPlayerId
        && ctx().stage == GameStage::UNKNOWN
        && std::empty(ctx().cardsOnTable)
        && ctx().canStartGame()
        && (!player.hand.empty() || isFourPlayerGame());
    if (shouldAnimateInitialDeal) { ctx().pendingInitialDeal = true; }
    if (playerId == ctx().myPlayerId and not ctx().isGameStarted) {
        static constexpr auto GameStartDelay = 500ms;
        const auto epoch = ctx().gameEpoch;
        const auto soundEpoch = ctx().sound.gameStartEpoch;
        const auto isSameGame = [epoch, soundEpoch] {
            return ctx().isLoggedIn and ctx().gameEpoch == epoch and ctx().sound.gameStartEpoch == soundEpoch;
        };
        // The first deal can arrive right after the ready check, so stagger the cue inside the pre-deal wait.
        waitFor(GameStartDelay / 2, [isSameGame] {
            if (isSameGame() and not ctx().isGameStarted) { playSound(ctx().sound.gameAboutToStarted); }
        });
        waitFor(GameStartDelay, [epoch, soundEpoch, isSameGame, shouldAnimateInitialDeal] {
            if (not isSameGame() or ctx().isGameStarted) { return; }
            ctx().isGameStarted = true;
            ctx().gameOverWindow.isVisible = false; // of the game before
            resetReadyCheck();
            playSound(ctx().sound.dealCards);
            if (shouldAnimateInitialDeal
                and ctx().canStartGame()
                and (not ctx().myPlayer().hand.empty() or isFourPlayerGame())
                and (not isFourPlayerGame() or not std::empty(ctx().forehandId))) {
                ctx().pendingInitialDeal = false;
                startInitialDealAnimations();
            }
            playGameStartedAfterCue(epoch, soundEpoch);
            waitFor(2500ms, [isSameGame] {
                if (isSameGame() and ctx().isGameStarted and not ctx().isGameOver) {
                    playMusic(ctx().sound.soundTrack, ctx().sound.isSoundTrackPaused);
                }
            });
        });
    } else if (shouldAnimateInitialDeal and (not isFourPlayerGame() or not std::empty(ctx().forehandId))) {
        ctx().pendingInitialDeal = false;
        startInitialDealAnimations();
    }
    if (shouldAnimateHandReveal) { startHandRevealAnimation(playerId); }
}

auto closeScoreSheetAndScoreboard() -> void
{
    ctx().scoreSheet.isVisible = false;
    ctx().scoreboard.isVisible = false;
}

[[nodiscard]] auto isAllPassGame() -> bool
{
    return rng::count_if(players(), [](const Player& p) { return not isDealer(p.id) and p.bid == PREF_PASS; })
        == static_cast<std::ptrdiff_t>(ActivePlayers);
}

auto handlePlayerTurn(const Message& msg) -> void
{
    using enum GameStage;
    auto playerTurn = makeMethod<PlayerTurn>(msg);
    if (not playerTurn) { return; }
    clearDecisionOdds();
    ctx().gameInput.cardPress.reset();
    ctx().turnActionSeen = false;
    ctx().turnPlayerId = playerTurn->player_id();
    const auto oldStage = ctx().stage;
    ctx().stage = playerTurn->stage();
    const auto minBid = playerTurn->min_bid();
    const auto passRound = playerTurn->pass_round();
    PREF_D(
        "turnPlayerId: {}, stage: {}, {}{}",
        ctx().turnPlayerId,
        GameStage_Name(ctx().stage),
        PREF_V(minBid),
        PREF_B(passRound));
    assert(not std::empty(minBid));
    const auto minRank = std::invoke([&] {
        if (minBid == PREF_SIX) { return AllRanks; }
        if (minBid == PREF_SEVEN) { return bidRank(PREF_SIX); }
        return bidRank(PREF_SEVEN);
    });
    if (minRank != AllRanks) {
        auto& rank = ctx().bidding.rank;
        rank = (rank == AllRanks) ? minRank : std::max(minRank, rank);
    }
    ctx().bidding.passRound = passRound;
    const auto isMyTurn = pref::isMyTurn();
    if (oldStage == TALON_PICKING and ctx().stage != TALON_PICKING) {
        const auto seats = getTableSeats();
        for (const auto& id : {seats.left, seats.right, seats.bottom}) {
            if (id != ctx().myPlayerId and isDeclarer(ctx().player(id))) {
                startHiddenTalonDiscardAnimation(id);
                setOpponentCardCount(id, 10);
            }
        }
    }
    // FIXME: On reconnection during talon picking, previously discarded cards are incorrectly restored to the hand
    if (ctx().stage == TALON_PICKING) {
        const auto talonCards = playerTurn->talon()
            | rv::transform([](const auto& cardName) { return getCard(cardName).name; })
            | rng::to_vector;
        if (not std::empty(talonCards)) {
            const auto allCardsAlreadyApplied = rng::all_of(talonCards, [&](const auto cardName) {
                const auto& card = getCard(cardName);
                return rng::contains(ctx().lastTrickOrTalon, card.name)
                    and (not isMyTurn or rng::contains(ctx().myPlayer().hand, &card));
            });
            if (not ctx().practiceReplay.awaitingSnapshot
                and not allCardsAlreadyApplied
                and not rng::equal(ctx().pendingTalonReveal, talonCards)) {
                ctx().pendingTalonReveal = std::move(talonCards);
                ctx().pendingTalonRevealStartedAt = ctx().window.GetTime();
                ctx().pendingTalonRevealUntil = ctx().window.GetTime() + (isPractice() and not isMyTurn ? 0.65 : 2.0);
            }
        }
        applyPendingTalonReveal();
        auto nextLastTrickOrTalon = ctx().lastTrickOrTalon;
        for (const auto& cardName : playerTurn->talon()) {
            const auto& card = getCard(cardName);
            // Note: On reconnection, the cards are already sent by DealCards, so they must not be inserted twice
            if (rng::contains(ctx().pendingTalonReveal, card.name)
                or rng::contains(ctx().talonTransferCards, card.name)) {
                continue;
            }
            if (not rng::contains(nextLastTrickOrTalon, card.name)) { nextLastTrickOrTalon.push_back(card.name); }
            if (isMyTurn and not rng::contains(ctx().myPlayer().hand, &card)) {
                ctx().myPlayer().hand.emplace_back(&card);
            }
        }
        setLastTrickOrTalon(std::move(nextLastTrickOrTalon));
        // TODO: Sorting should be skipped if no cards were added above
        if (isMyTurn) { ctx().myPlayer().sortCards(); }
        sendRequestDecisionOdds();
        return;
    }
    if (not isPractice()) {
        const auto canOfferInContractGame = [&] {
            if (not isOpenNonPassGame()) { return false; }
            if (isDeclarer(ctx().myPlayer())) { return isMyTurn; }
            if (isActiveWhister(ctx().myPlayer())) { return isMyTurn or isMyTurnOnBehalfOfSomeone(); }
            return false;
        };
        ctx().offerButton.isPossible = ctx().stage == GameStage::PLAYING
            and not areMyOffersBlocked()
            and (isAllPassGame() ? isMyTurn : canOfferInContractGame());
        if (ctx().offerPopUp.isVisible) { ctx().offerButton.isPossible = false; }
        if (not ctx().offerButton.isPossible) { ctx().offerButton.isVisible = false; }
    }
    if (not isMyTurn) { return; }
    if (ctx().stage == WITHOUT_TALON) {
        ctx().bidding.rank -= 7;
        ctx().bidding.isVisible = true;
        closeScoreSheetAndScoreboard();
        return;
    }
    if (ctx().stage == BIDDING) {
        ctx().bidding.isVisible = true;
        closeScoreSheetAndScoreboard();
        return;
    }
    if (ctx().stage == WHISTING) {
        ctx().whisting.canHalfWhist = playerTurn->can_half_whist();
        ctx().whisting.isVisible = true;
        closeScoreSheetAndScoreboard();
        return;
    }
    if (ctx().stage == HOW_TO_PLAY) {
        ctx().howToPlay.isVisible = true;
        closeScoreSheetAndScoreboard();
        return;
    }
}

auto showSeatDecision(Player& player, const SeatDecision::Kind kind, const std::string& choice) -> std::uint64_t
{
    playDecisionSound(
        choice == PREF_PASS                   ? UiSound::Pass
            : kind == SeatDecision::Kind::Bid ? UiSound::Bid
                                              : UiSound::Whist);
    ctx().turnActionSeen = true;
    const auto now = ctx().window.GetTime();
    auto& decisions = player.seatDecisions;
    // A fast run of bot turns can deliver several choices in one frame. Don't overwrite earlier decisions.
    const auto startedAt = decisions.empty() ? now : std::max(now, decisions.back().startedAt + SeatDecision::duration);
    const auto id = ++ctx().gameInput.nextSeatDecisionId;
    decisions.push_back({kind, choice, startedAt, id});
    return id;
}

auto undoSeatDecision(Player& player, const std::uint64_t id) -> void
{
    std::erase_if(player.seatDecisions, [id](const SeatDecision& decision) { return decision.id == id; });
    ctx().turnActionSeen = false;
}

[[nodiscard]] auto isRemoteTurnAction(const PlayerId& playerId) -> bool
{
    return playerId != ctx().myPlayerId
        and isPlayerTurn(playerId)
        and not ctx().isRestoringDeal
        and not ctx().turnActionSeen;
}

auto handleBidding(const Message& msg) -> void
{
    auto bidding = makeMethod<Bidding>(msg);
    if (not bidding) { return; }
    const auto playerId = std::string{bidding->player_id()};
    auto bid = std::string{bidding->bid()};
    auto newRank = bidRank(bid);
    auto& curRank = ctx().bidding.rank;
    if (ctx().myPlayerId == ctx().forehandId and newRank != 0) { --newRank; }
    if ((newRank >= curRank or curRank == AllRanks) and (bid != PREF_PASS or curRank == AllRanks)) {
        ctx().bidding.bid = bid;
        ctx().bidding.playerId = playerId;
    }
    if (bid != PREF_PASS and (newRank > curRank or curRank == AllRanks)) { curRank = newRank; }
    PREF_DD(playerId, bid, curRank, newRank);
    auto& player = ctx().player(playerId);
    using enum GameStage;
    if ((ctx().stage == BIDDING or ctx().stage == TALON_PICKING or ctx().stage == WITHOUT_TALON)
        and isRemoteTurnAction(playerId)) {
        showSeatDecision(player, SeatDecision::Kind::Bid, bid);
    }
    player.bid = std::move(bid);
}

auto handleWhisting(const Message& msg) -> void
{
    auto whisting = makeMethod<Whisting>(msg);
    if (not whisting) { return; }
    const auto playerId = std::string{whisting->player_id()};
    auto choice = std::string{whisting->choice()};
    PREF_DD(playerId, choice);
    auto& player = ctx().player(playerId);
    // An empty choice or a server adjustment of the other defender isn't their decision.
    if (not choice.empty() and ctx().stage == GameStage::WHISTING and isRemoteTurnAction(playerId)) {
        showSeatDecision(player, SeatDecision::Kind::Whist, choice);
    }
    player.whistingChoice = std::move(choice);
}

auto handleOpenWhistPlay(const Message& msg) -> void
{
    auto openWhistPlay = makeMethod<OpenWhistPlay>(msg);
    if (not openWhistPlay) { return; }
    const auto activeWhisterId = std::string{openWhistPlay->active_whister_id()};
    auto passiveWhisterId = std::string{openWhistPlay->passive_whister_id()};
    PREF_DD(activeWhisterId, passiveWhisterId);
    auto& activeWhister = ctx().player(activeWhisterId);
    activeWhister.playsOnBehalfOf = std::move(passiveWhisterId);
}

auto handleHowToPlay(const Message& msg) -> void
{
    const auto howToPlay = makeMethod<HowToPlay>(msg);
    if (not howToPlay) { return; }
    const auto playerId = std::string{howToPlay->player_id()};
    const auto choice = howToPlay->choice();
    if (not choice.empty() and ctx().stage == GameStage::HOW_TO_PLAY and isRemoteTurnAction(playerId)) {
        playDecisionSound(UiSound::Select);
        ctx().turnActionSeen = true;
    }
    ctx().player(playerId).howToPlayChoice = choice;
    PREF_DD(playerId, choice);
}

// Every change of the flag counts, so that the rollback of a refused request knows whether it is still its own mark
auto setOfferedThisTurn(const bool value) -> void
{
    ctx().gameInput.offeredThisTurn = value;
    ++ctx().gameInput.offeredThisTurnRevision;
}

auto clearOffers() -> void
{
    for (auto& player : players()) {
        player.offer = Offer::NO_OFFER;
        player.offerTricks = 0;
    }
    ctx().offerButton.clear();
    ctx().offerPopUp = {};
}

[[nodiscard]] auto isSpectatedBotReply(const MakeOffer& offer) -> bool
{
    if (ctx().offerPopUp.botProposalUntil == 0.0
        or (offer.offer() != Offer::OFFER_ACCEPTED and offer.offer() != Offer::OFFER_DECLINED)) {
        return false;
    }
    const auto responder = ctx().players.find(PlayerId{offer.player_id()});
    return responder != ctx().players.end() and responder->second.isBot;
}

auto playOfferSound(const Offer offer) -> void
{
    if (offer == Offer::OFFER_REQUESTED) {
        playSound(UiSound::Send);
    } else if (offer == Offer::OFFER_ACCEPTED) {
        playSound(UiSound::Confirm);
    } else if (offer == Offer::OFFER_DECLINED) {
        playSound(UiSound::Cancel);
    }
}

auto handleMakeOffer(const Message& msg) -> void
{
    const auto makeOffer = makeMethod<MakeOffer>(msg);
    if (not makeOffer) { return; }
    const auto playerId = std::string{makeOffer->player_id()};
    const auto offer = makeOffer->offer();
    if (isPractice() and not ctx().players.contains(playerId)) { return; }
    if (playerId == ctx().myPlayerId or offer == Offer::OFFER_DECLINED) { ctx().gameInput.offerInFlight = false; }
    if (offer == Offer::OFFER_REQUESTED and areOffersBlockedFor(ctx().player(playerId))) { return; }
    if (playerId != ctx().myPlayerId and not makeOffer->reconnect_snapshot()) { playOfferSound(offer); }
    if (isPractice()) {
        // A held click belongs to the old controls, not to an answer that just appeared.
        if (offer != Offer::OFFER_ACCEPTED or playerId == ctx().myPlayerId) {
            ctx().gamePause.suppressActionRelease = true;
        }
        if (offer == Offer::OFFER_REQUESTED) {
            if (playerId == ctx().myPlayerId and not isAllPassGame()) { setOfferedThisTurn(true); }
            clearOffers();
            ctx().offerStatusMessage.clear();
            if (playerId == ctx().myPlayerId
                and not isAllPassGame()
                and isDeclarer(ctx().myPlayer())
                and hasOtherHuman()) {
                ctx().offerButton.beenClicked = true;
            }
        } else if (offer == Offer::OFFER_ACCEPTED and playerId == ctx().myPlayerId) {
            // Other answers may still be due. Keep cards locked until a decline or the end of the deal.
            ctx().offerPopUp.isVisible = false;
        }
    }
    // the server tells a returning player the answer it already has (nobody else is told of one's own answer)
    if (not isPractice() and offer == Offer::OFFER_ACCEPTED and playerId == ctx().myPlayerId) {
        ctx().offerPopUp.isVisible = false;
    }
    ctx().player(playerId).offer = offer;
    ctx().player(playerId).offerTricks = makeOffer->tricks();
    PREF_D(
        "{}, state: {}, tricks: {}",
        PREF_V(playerId),
        Offer_Name(ctx().player(playerId).offer),
        ctx().player(playerId).offerTricks);
    if (offer == Offer::OFFER_REQUESTED) {
        ++ctx().gameInput.offerRevision;
        ctx().offerStatusMessage.clear();
        if (isAllPassGame()) {
            if (playerId != ctx().myPlayerId and not makeOffer->reconnect_snapshot()) {
                constexpr auto totalTricksPerDeal = 10;
                const auto remainingTricks
                    = std::max(0, totalTricksPerDeal - sum(players() | rv::transform(&Player::tricksTaken)));
                const auto& requester = ctx().player(playerId);
                ctx().offerStatusMessage.show(
                    GameText::TakeMoreTotal,
                    requester.name,
                    ctx().window.GetTime(),
                    std::pair{remainingTricks, requester.tricksTaken + remainingTricks});
            }
            ctx().offerButton.isPossible = false;
            ctx().offerButton.isVisible = false;
            return;
        }
        const auto needsMyAnswer = shouldRespondToOffer(playerId);
        ctx().offerPopUp = {.isVisible = needsMyAnswer, .requesterId = playerId};
        if (isPractice()
            and not ctx().practiceReplay.awaitingSnapshot
            and not isAllPassGame()
            and not needsMyAnswer
            and ctx().player(playerId).isBot) {
            ctx().offerPopUp.botProposalUntil = emscripten_get_now() + PracticeOfferCaptionMs;
        }
        ctx().offerButton.isPossible = false;
        ctx().offerButton.isVisible = false;
        if (ctx().offerPopUp.isVisible) { ctx().gamePause.suppressActionRelease = true; }
        return;
    }
    if (offer == Offer::OFFER_ACCEPTED) {
        if (playerId == ctx().myPlayerId) {
            ctx().offerStatusMessage.clear();
        } else if (not makeOffer->reconnect_snapshot()) {
            ctx().offerStatusMessage.show(GameText::OfferAccepted, ctx().player(playerId).name, ctx().window.GetTime());
        }
    }
    if (offer == Offer::OFFER_DECLINED) {
        ++ctx().gameInput.offerRevision;
        const auto declineForDeal = makeOffer->decline_for_deal();
        if (declineForDeal) {
            if (isDeclarer(ctx().player(playerId))) {
                ctx().defenderOffersBlocked = true;
            } else {
                ctx().declarerOffersBlocked = true;
            }
            ctx().gamePause.suppressActionRelease = true;
        }
        ctx().offerStatusMessage.show(GameText::OfferDeclined, ctx().player(playerId).name, ctx().window.GetTime());
        if (isPractice() or declineForDeal) {
            clearOffers();
        } else {
            whenOfferDeclined(playerId);
        }
    }
}

auto handlePlayCard(const Message& msg) -> void
{
    auto playCard = makeMethod<PlayCard>(msg);
    if (not playCard) { return; }
    setOfferedThisTurn(false);
    auto playerId = std::string{playCard->player_id()};
    const auto cardName = playCard->card();
    const auto& pending = ctx().gameInput.cardPlay;
    const auto isLocalPlay = pending and pending->playerId == playerId and pending->card == cardName;
    if (isLocalPlay) {
        ctx().gameInput.cardPlay.reset();
        playSound(ctx().sound.placeCard);
    }
    PREF_DD(playerId, cardName);
    const auto revealFromBack = playerId != ctx().myPlayerId && std::empty(ctx().player(playerId).hand);
    const auto visibleHandBeforePlay = ctx().player(playerId).hand;
    const auto hiddenCardCountBeforePlay = revealFromBack ? opponentCardCount(playerId) : 0;

    const auto& card = getCard(cardName);
    if (playerId != ctx().myPlayerId) {
        if (const auto count = opponentCardCount(playerId); count > 0) { setOpponentCardCount(playerId, count - 1); }
    }

    ctx().player(playerId).hand |= rng::actions::remove_if(equalTo(cardName), &Card::name);
    if (std::empty(ctx().cardsOnTable) and not ctx().passGameTalon.exists()) { ctx().leadSuit = cardSuit(cardName); }
    ctx().cardsOnTable.insert_or_assign(playerId, &card);
    if (ctx().practiceReplay.awaitingSnapshot) { return; }
    // The played card can reach the client before the next PlayerTurn (or an early deal end).
    if (isPractice()) { ctx().turnPlayerId.clear(); }
    if (not isCardMoving(playerId)) {
        const auto fromHint = ctx().cardPositions.contains(cardName) ? std::optional{ctx().cardPositions.at(cardName)}
            : revealFromBack ? hiddenHandTopmostCardPosition(playerId, hiddenCardCountBeforePlay)
                             : std::nullopt;
        const auto from
            = fromHint.value_or(handAnchor(playerId).value_or(playedCardPosition(playerId).value_or(r::Vector2{})));
        const auto to = playedCardPosition(playerId).value_or(from);
        const auto durationMs = cardMotionDurationMs(from, to);
        if (playerId == ctx().myPlayerId && !ctx().myHandReflowAnimation.has_value()) {
            auto futureHand = ctx().myPlayer().hand;
            startMyHandReflowAnimation(visibleHandBeforePlay, futureHand, durationMs);
        } else if (!revealFromBack && !std::empty(ctx().player(playerId).hand)) {
            auto futureHand = ctx().player(playerId).hand;
            startVisibleHandReflowAnimation(playerId, visibleHandBeforePlay, futureHand, durationMs);
        } else if (revealFromBack) {
            startHiddenHandReflowAnimation(
                playerId, hiddenCardCountBeforePlay, hiddenCardCountBeforePlay - 1, durationMs);
        }
        startCardMove(playerId, card, fromHint, revealFromBack, not isLocalPlay);
    }
}

auto handleGamePauseState(const Message& msg) -> void
{
    const auto state = makeMethod<GamePauseState>(msg);
    if (not state) { return; }
    auto& pause = ctx().gamePause;
    const auto isResuming = pause.id != 0 and state->pause_id() == 0;
    if (pause.id != state->pause_id() or pause.needsSnapshot) {
        pause.suppressActionRelease = true;
        pause.pressedId.reset();
    }
    holdReconnectCountdowns(state->pause_id() != 0);
    // the clock of the turn stops with the pause at once, before the server tells where (TurnClock follows)
    if (state->pause_id() != 0) { ctx().timeControl.hold(ctx().window.GetTime()); }
    const auto resumeAfter = static_cast<double>(state->resume_after_ms()) / 1000.0;
    if (pause.id != state->pause_id()) {
        if (pause.hasState and not pause.needsSnapshot) { playSound(switchSound(isResuming)); }
        pause.since = ctx().window.GetTime();
        pause.resumeWait = resumeAfter;
    } else {
        // the state of the same pause again (a refused request, a reconnection): the wait is as long as it was
        pause.resumeWait = std::max(pause.resumeWait, resumeAfter);
    }
    pause.id = state->pause_id();
    pause.pausedBy = state->paused_by();
    pause.pausesLeft = state->pauses_left();
    pause.resumeAt = ctx().window.GetTime() + resumeAfter;
    pause.lockoutEndsAt = ctx().window.GetTime() + static_cast<double>(state->lockout_left_ms()) / 1000.0;
    pause.hasState = true;
    pause.needsSnapshot = false;
    ctx().gameClock.set(
        static_cast<double>(state->game_time_ms()) / 1000.0, state->pause_id() == 0, ctx().window.GetTime());
    const auto& method = state->blocked_method();
    if (method == "PlayCard") { ctx().gameInput.cardPlay.reset(); }
    if (method == "DiscardTalon") { ctx().gameInput.downThree.reset(); }
    if (method == "MakeOffer" and (isPractice() or ctx().gameInput.offerInFlight)) {
        ctx().gameInput.offerInFlight = false;
        pause.suppressActionRelease = true;
    }
    if (const auto it = ctx().gameInput.undo.find(method); it != ctx().gameInput.undo.end()) {
        it->second();
        ctx().gameInput.undo.erase(it);
    }
    if (isResuming and isDecisionOddsActive() and not activeDecisionOdds()) {
        clearDecisionOdds();
        sendRequestDecisionOdds();
    }
}

[[nodiscard]] constexpr auto clockSeconds(const std::uint32_t ms) noexcept -> double
{ return static_cast<double>(ms) / 1000.0; }

// The clock of the turn as the server has it now: it counts down from here. A new turn of the own player that starts
// without any bonus left is told at once: if this turn is over, the game is lost.
auto handleTurnClock(const Message& msg) -> void
{
    const auto clock = makeMethod<TurnClock>(msg);
    if (not clock) { return; }
    auto& control = ctx().timeControl;
    const auto now = ctx().window.GetTime();
    const auto playerId = PlayerId{clock->player_id()};
    // a pause, its resume and a reconnection tell the same turn again, with less of it left
    const auto isNewTurn
        = not std::empty(playerId) and (playerId != control.playerId or clock->turn_left_ms() == clock->turn_ms());
    control.playerId = playerId;
    control.turnLeft = clockSeconds(clock->turn_left_ms());
    control.bonusLeft.clear();
    for (const auto& [id, left] : clock->bonus_left_ms()) {
        control.bonusLeft.insert_or_assign(PlayerId{id}, clockSeconds(left));
    }
    control.turnSeconds = clockSeconds(clock->turn_ms());
    control.bonusSeconds = clockSeconds(clock->bonus_ms());
    control.since = now;
    control.isRunning = clock->running() and not std::empty(playerId);
    control.hasState = true;
    PREF_D(
        "playerId: {}, turnLeft: {} ms, running: {}, turns: {}",
        playerId,
        clock->turn_left_ms(),
        clock->running(),
        isNewTurn ? "new" : "same");
    if (playerId != ctx().myPlayerId) {
        control.notice = {}; // of the own turn, which is over
        return;
    }
    if (not isNewTurn) { return; }
    control.hasToldBonus = false;
    control.lastTick = 0;
    control.notice = {};
    if (control.bonusOf(playerId, now) < NoBonusSeconds) {
        control.tell(GameText::NoBonusTimeLeft, GameText::LoseOnTimeWarning, true, now);
        playSound(ctx().sound.noBonusTimeLeft);
    }
}

// A player has run out of time: the game is over (DealFinished follows), and everyone is told what it cost them
auto handleLostOnTime(const Message& msg) -> void
{
    const auto lost = makeMethod<LostOnTime>(msg);
    if (not lost) { return; }
    const auto playerId = PlayerId{lost->player_id()};
    PREF_D("playerId: {}, penalty: {}, bonus: {}", playerId, lost->mmr_penalty(), lost->mmr_bonus());
    auto& control = ctx().timeControl;
    control.hold(ctx().window.GetTime());
    control.bonusLeft.insert_or_assign(playerId, 0.0);
    if (control.playerId == playerId) { control.turnLeft = 0.0; }
    control.notice = {};
    const auto it = ctx().players.find(playerId);
    ctx().gameOverWindow
        = {.isVisible = true,
           .reason = GameOverWindow::Reason::LostOnTime,
           .playerId = playerId,
           .playerName = it != std::end(ctx().players) ? it->second.name : PlayerName{},
           .penalty = lost->mmr_penalty(),
           .bonus = lost->mmr_bonus(),
           .rect = {}};
    // the one who ran out hears it in a match only, where it costs them
    if (playerId == ctx().myPlayerId and lost->mmr_penalty() > 0) { playSound(ctx().sound.noBonusTimeLeft); }
}

auto handleGameState(const Message& msg) -> void
{
    auto gameState = makeMethod<GameState>(msg);
    if (not gameState) { return; }
    ctx().isRestoringDeal = false;
    ctx().practiceReplay.awaitingSnapshot = false;
    ctx().declarerOffersBlocked = gameState->declarer_offers_blocked();
    ctx().defenderOffersBlocked = gameState->defender_offers_blocked();
    ctx().isDecisionOddsEnabled = gameState->decision_odds_enabled();
    // only the state of a reconnection tells it: the client has lost whether its player proposed on this turn
    if (gameState->has_offered_this_turn()) { setOfferedThisTurn(gameState->offered_this_turn()); }
    // the shown hand makes the next proposal an offer, not the reveal of the cards
    if (gameState->has_hand_revealed()) { ctx().offerButton.beenClicked = gameState->hand_revealed(); }
    if (not ctx().isDecisionOddsEnabled) { clearDecisionOdds(); }
    if (areMyOffersBlocked()) { ctx().offerButton.clear(); }
    ctx().lastTrickOrTalonTransition.reset();
    ctx().pendingLastTrickOrTalon.clear();
    ctx().pendingLastTrickOrTalonAt = 0.0;
    ctx().lastTrickOrTalon.clear();
    ctx().lastTrickOrTalonRevealStartedAt = 0.0;
    for (auto&& cardName : gameState->last_trick()) {
        PREF_DD(cardName);
        const auto& card = getCard(cardName);
        ctx().lastTrickOrTalon.push_back(card.name);
    }
    for (auto&& tricks : gameState->taken_tricks()) {
        const auto playerId = std::string{tricks.player_id()};
        auto&& tricksTaken = tricks.taken();
        PREF_DD(playerId, tricksTaken);
        setPlayerTricksTaken(playerId, tricksTaken);
    }
    for (auto&& cardsLeft : gameState->cards_left()) {
        const auto playerId = std::string{cardsLeft.player_id()};
        auto&& cardsLeftCount = cardsLeft.count();
        PREF_DD(playerId, cardsLeftCount);
        if (playerId != ctx().myPlayerId) { setOpponentCardCount(playerId, std::min(cardsLeftCount, 10)); }
    }
}

auto collectTrick(const TrickFinished& trickFinished) -> void
{
    auto winnerPlayerId = PlayerId{};
    auto totalTricks = 0;
    for (const auto& tricks : trickFinished.tricks()) {
        const auto playerId = PlayerId{tricks.player_id()};
        const auto tricksTaken = tricks.taken();
        totalTricks += tricksTaken;
        PREF_DD(playerId, tricksTaken);
        if (ctx().player(playerId).tricksTaken != tricksTaken) { winnerPlayerId = playerId; }
    }
    ctx().showScoreSheetAfterTrickCollection
        = not isPractice() and (isDealer(ctx().myPlayerId) ? totalTricks >= 10 : std::empty(ctx().myPlayer().hand));
    assert(std::size(ctx().cardsOnTable) == 3);
    ctx().pendingLastTrickOrTalon = ctx().cardsOnTable | rv::values | rv::transform(&Card::name) | rng::to_vector;
    const auto collectedTalonCard = ctx().passGameTalon.pop();
    if (collectedTalonCard != nullptr) { ctx().pendingLastTrickOrTalon.push_back(collectedTalonCard->name); }
    rng::sort(ctx().pendingLastTrickOrTalon, cardLess());
    const auto trickCounterDelayMs
        = trickCollectionDurationMs(winnerPlayerId, collectedTalonCard) * TricksTakenAnimationDelayFraction;
    ctx().pendingLastTrickOrTalonAt = emscripten_get_now() + trickCounterDelayMs;
    for (const auto& tricks : trickFinished.tricks()) {
        const auto playerId = PlayerId{tricks.player_id()};
        setPlayerTricksTaken(
            playerId,
            tricks.taken(),
            playerId == winnerPlayerId ? trickCounterDelayMs : 0.0,
            TricksTakenAnimation::Axis::Vertical);
    }
    startTrickCollection(winnerPlayerId, collectedTalonCard);
}

auto handleTrickFinished(const Message& msg) -> void
{
    auto trickFinished = makeMethod<TrickFinished>(msg);
    if (not trickFinished) { return; }
    PREF_D();
    ctx().isGameFreezed = true;
    if (isPractice()) {
        ctx().practiceReplay.finishedTrick = std::move(*trickFinished);
        ctx().practiceReplay.resumeAt = emscripten_get_now() + 350.0;
        return;
    }
    waitFor(1s, [epoch = ctx().gameEpoch, trick = std::move(*trickFinished)] {
        if (ctx().gameEpoch == epoch and ctx().isGameFreezed) { collectTrick(trick); }
    });
}

// Leave the end screen from the toolbar, or when its timer expires.
auto returnToLobby() -> void
{
    if (isPractice()) {
        ctx().practiceReplay.lobbyDismissed = true;
        if (ctx().practiceReplay.legacyLeaveRequested) { sendLeaveParty(); }
        return;
    }
    ++ctx().gameEpoch;
    ctx().sound.stopAllMusic();
    ctx().sound.withoutTableSounds();
    ctx().clear();
    ctx().scoreSheet.clear();
    ctx().gameOverWindow = {};
    ctx().timeControl = {};
    ctx().isGameStarted = false;
    ctx().gameOrder.clear();
    removeDepartedPlayers();
    syncAudioPeers();
    // Players of a match go back alone. If the server's LeaveParty is still in flight, its handler will send the reply.
    if (std::exchange(ctx().leavesMatch, false)) {
        sendLeaveParty();
        return;
    }
    // A party member who returned early may have started a ready check while we were still at the table.
    if (ctx().areAllPlayersJoined()
        and ctx().partyKind == PartyKind::PARTY
        and not ctx().readyCheckPopUp.isVisible
        and ctx().myPlayer().readyCheckState != ReadyCheckState::ACCEPTED) {
        ctx().startGameButton.isVisible = true;
    }
}

// The scores of the game and of its last deal, as `DealFinished` and `ScoreSheetState` tell them. Practice has no
// rating: its last deal's result is the change of the settled totals, which reflects their rounding.
auto setScoreSheet(const auto& message) -> void
{
    const auto toSheet = [](const auto& map) { // clang-format off
        return map | rv::transform(unpair([](const auto& playerId, const auto& score) {
            return std::pair{playerId, Score{
                .dump = score.dump().values() | rng::to_vector,
                .pool = score.pool().values() | rng::to_vector,
                .whists = score.whists() | rv::transform(unpair([](const auto& id, const auto& whist) {
                    return std::pair{id, whist.values() | rng::to_vector};
            })) | rng::to<std::map>}};
        })) | rng::to<ScoreSheet>; // clang-format on
    };
    auto& sheet = ctx().scoreSheet;
    sheet.score = toSheet(message.score_sheet());
    sheet.lastDealScore = toSheet(message.last_deal_score_sheet());
    if (not isPractice()) {
        sheet.lastDealResult = message.last_deal_mmr()
            | rv::transform(unpair([](const auto& playerId, const auto& mmr) { return std::pair{playerId, mmr}; }))
            | rng::to<FinalResult>();
    } else if (std::empty(sheet.lastDealScore)) {
        sheet.lastDealResult.clear();
    } else {
        // Settle the sheet before and after the deal so rounding is reflected.
        auto scoreBefore = makeFinalScore(sheet.score);
        sheet.lastDealResult = calculateFinalResult(scoreBefore);
        for (const auto& [playerId, deal] : makeFinalScore(sheet.lastDealScore)) {
            auto& previous = scoreBefore.at(playerId);
            previous.dump -= deal.dump;
            previous.pool -= deal.pool;
            for (const auto& [opponentId, whist] : deal.whists) { previous.whists.at(opponentId) -= whist; }
        }
        const auto resultBefore = calculateFinalResult(std::move(scoreBefore));
        for (auto& [playerId, result] : sheet.lastDealResult) { result -= resultBefore.at(playerId); }
    }
}

// The score so far, for a client that comes back to a game
auto handleScoreSheetState(const Message& msg) -> void
{
    const auto state = makeMethod<ScoreSheetState>(msg);
    if (not state) { return; }
    setScoreSheet(*state);
}

auto handleDealFinished(const Message& msg) -> void
{
    const auto dealFinished = makeMethod<DealFinished>(msg);
    // An abandonment between deals ends the game after the last deal was already reported.
    if (not dealFinished or ctx().isGameOver or (ctx().isDealFinished and not dealFinished->is_game_over())) { return; }
    if (const auto cards = std::exchange(ctx().gameInput.downThree, std::nullopt)) {
        if (not std::empty(*cards)) {
            startMyTalonDiscardAnimation(*cards);
            removeCardsFromHand(ctx().myPlayer(), *cards);
        } else if (not isChoosingContractAfterDiscard()) {
            setLastTrickOrTalon({});
        }
    }
    ctx().talonDiscardPopUp.isVisible = false;
    ctx().talonDiscardPopUp.isDownThreeTricks = false;
    ctx().bidding.isVisible = false;
    ctx().isDealFinished = true;
    ctx().gameInput = {};
    clearDecisionOdds();
    clearOffers();
    const auto now = ctx().window.GetTime();
    const auto downThreePlayerId = PlayerId{dealFinished->down_three_player_id()};
    if (not std::empty(downThreePlayerId)
        and downThreePlayerId != ctx().myPlayerId
        and ctx().players.contains(downThreePlayerId)) {
        playSound(UiSound::Pass);
        ctx().offerStatusMessage.show(GameText::DownThree, ctx().player(downThreePlayerId).name, now);
    }
    const auto isDealEndNotice = [](const GameText text) {
        return text == GameText::DownThree or text == GameText::OfferAccepted or text == GameText::TakeMoreTotal;
    };
    if (ctx().offerStatusMessage.text != GameText::None
        and (not isDealEndNotice(ctx().offerStatusMessage.text) or now >= ctx().offerStatusMessage.visibleUntil)) {
        ctx().offerStatusMessage.clear();
    }
    ctx().offerButton.beenClicked = false;
    ctx().isGameOver = dealFinished->is_game_over();
    if (ctx().isGameOver) {
        ctx().sound.stopAllMusic(); // the end screen has no music
        // the end screen keeps the time of the whole game
        auto clock = ctx().gameClock;
        if (clock.hasState) { clock.set(clock.seconds(now), false, now); }
        // and the bonus time that every player had left, nobody's turn running
        auto timeControl = ctx().timeControl;
        timeControl.hold(now);
        timeControl.playerId.clear();
        timeControl.notice = {};
        clearGamePause();
        ctx().gameClock = clock;
        ctx().timeControl = timeControl;
    }
    PREF_DD(ctx().isGameOver);
    // An early end can omit any of the previously reported score maps.
    if (not dealFinished->score_sheet().empty()) {
        const auto previousSheet = ctx().scoreSheet;
        setScoreSheet(*dealFinished);
        if (dealFinished->last_deal_score_sheet().empty()) {
            ctx().scoreSheet.lastDealScore = previousSheet.lastDealScore;
        }
        if (not isPractice() and dealFinished->last_deal_mmr().empty()) {
            ctx().scoreSheet.lastDealResult = previousSheet.lastDealResult;
        }
    }
    // A game that ends before its last deal (abandoned, lost on time) shows its score sheet at once, between the deals
    // too; one that is played out shows it after the last trick is collected
    const auto isEndedEarly
        = ctx().isGameOver and (ctx().gameOverWindow.isVisible or not std::empty(ctx().departedPlayers));
    if (isEndedEarly) { ctx().offerStatusMessage.clear(); }
    const auto hasDealEndNotice = ctx().offerStatusMessage.text != GameText::None and not isEndedEarly;
    if (hasDealEndNotice) {
        ctx().offerStatusMessage.visibleUntil = now + DealNoticeSeconds;
        ctx().scoreSheet.isVisible = false;
        waitFor(std::chrono::milliseconds{static_cast<int>(DealNoticeMs)}, [epoch = ctx().gameEpoch] {
            if (ctx().gameEpoch == epoch and ctx().isDealFinished) { ctx().scoreSheet.isVisible = true; }
        });
    } else if (
        isPractice()
        or not std::empty(ctx().myPlayer().hand)
        or (isDealer(ctx().myPlayerId)
            and not ctx().isGameFreezed
            and std::empty(ctx().trickCollections)
            and std::empty(ctx().movingCards))
        or isEndedEarly) {
        ctx().scoreSheet.isVisible = true;
    } else if (isDealer(ctx().myPlayerId)) {
        ctx().pendingDealerScoreSheet = true;
    }
    if (ctx().isGameOver) {
        if (ctx().areAllPlayersJoined()) {
            // A player who has already left the end screen (or logged out) isn't touched by the old timer.
            waitFor(5s, [epoch = ctx().gameEpoch] {
                if (ctx().gameEpoch == epoch) { returnToLobby(); }
            });
        } else {
            returnToLobby();
        }
    }
}

auto handleSpeechBubble(const Message& msg) -> void
{
    const auto speechBubble = makeMethod<SpeechBubble>(msg);
    if (not speechBubble or not phrasesAvailable()) { return; }
    PREF_D("playerId: {}, text: {}", speechBubble->player_id(), speechBubble->text());
    ctx().phrasesMenu.text.insert_or_assign(std::string{speechBubble->player_id()}, std::string{speechBubble->text()});
    if (speechBubble->player_id() != ctx().myPlayerId) { playSound(UiSound::Send); }
}

auto handleAudioSignal(const Message& msg) -> void
{
    const auto signal = makeMethod<AudioSignal>(msg);
    if (not signal or not voiceAvailable()) { return; }
    // Apply the same wire limits before even copying a signal into the pre-init queue.
    if (signal->data().size() > 65536
        or signal->from_player_id().size() > 128
        or (signal->kind() != "offer"
            and signal->kind() != "answer"
            and signal->kind() != "candidate"
            and signal->kind() != "ready"
            and signal->kind() != "bye")) {
        return;
    }
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM(
        {
            if (!Module.prefAudio) {
                Module.prefAudioPendingSignals = Module.prefAudioPendingSignals || [];
                if (Module.prefAudioPendingSignals.length < 256) {
                    Module.prefAudioPendingSignals.push({
                        from: UTF8ToString($0),
                        kind: UTF8ToString($1),
                        data: UTF8ToString($2),
                    });
                }
                return;
            }
            Module.prefAudio.handleSignal(
                UTF8ToString($0), // from
                UTF8ToString($1), // kind
                UTF8ToString($2)); // data
        },
        std::string{signal->from_player_id()}.c_str(),
        std::string{signal->kind()}.c_str(),
        std::string{signal->data()}.c_str());
#pragma GCC diagnostic pop
    // clang-format on
}

auto handlePingPong(const Message& msg) -> void
{
    const auto pingPong = makeMethod<PingPong>(msg);
    if (not pingPong) { return; }
    const auto id = pingPong->id();
    if (not ctx().ping.sentAt.contains(id)) { return; }
    ctx().ping.rtt = emscripten_get_now() - ctx().ping.sentAt[id];
    ctx().ping.sentAt.erase(id);
}

auto updateScoreboardTable() -> void
{
    const auto& games = ctx().scoreboard.userGames.games();
    const auto totalGames = std::ssize(games);
    const auto totalWins = rng::count_if(games, std::bind_front(std::less{}, 0), &UserGame::mmr);
    const auto totalLosses = rng::count_if(games, std::bind_front(std::greater{}, 0), &UserGame::mmr);
    // none without a game won or lost: the scoreboard opens before the games arrive, and with none in the season
    const auto winRate = totalWins + totalLosses == 0
        ? std::string{"-"}
        : fmt::format(
              "{}% {}",
              static_cast<int>((static_cast<float>(totalWins) / static_cast<float>(totalWins + totalLosses)) * 100.f),
              ctx().localizeText(GameText::WinRate));
    const auto total = [&](auto proj) { return rng::accumulate(games, 0, std::plus{}, proj); };
    auto mmrDiff = games | rv::transform(&UserGame::mmr) | rv::partial_sum(std::plus{}) | rng::to_vector;
    rng::actions::reverse(mmrDiff);
    ctx().scoreboard.table = Scoreboard::Table{
        {ctx().localizeText(GameText::Date),
         ctx().localizeText(GameText::Time),
         ctx().localizeText(GameText::Duration),
         ctx().localizeText(GameText::Result),
         ctx().localizeText(GameText::MMR),
         ctx().localizeText(GameText::DPW),
         fmt::format("{} / {}", ctx().localizeText(GameText::Games), ctx().localizeText(GameText::Type))},
        {ctx().localizeText(GameText::Total),
         std::string{"-"},
         formatDuration(total(&UserGame::duration)),
         winRate,
         fmt::format("{}", rng::accumulate(games, 0, std::plus{}, &UserGame::mmr)),
         fmt::format("{}/{}/{}", total(&UserGame::dump), total(&UserGame::pool), total(&UserGame::whists)),
         std::format("{}", totalGames)}};
    const auto view
        = games | rv::reverse | rv::enumerate | rv::transform([&](auto&& index_game) {
              auto&& [index, game] = index_game;
              const auto result = (game.mmr() == 0)
                  ? ctx().localizeText(GameText::Draw)
                  : (game.mmr() > 0 ? ctx().localizeText(GameText::Win) : ctx().localizeText(GameText::Lost));
              return std::vector{
                  formatDate(game.timestamp()),
                  formatTime(game.timestamp()),
                  formatDuration(game.duration()),
                  fmt::format("{} ({}{})", result, result == ctx().localizeText(GameText::Win) ? "+" : "", game.mmr()),
                  fmt::format("{}{}", mmrDiff.at(index) <= 0 ? "" : "+", mmrDiff.at(index)),
                  fmt::format("{}/{}/{}", game.dump(), game.pool(), game.whists()),
                  game.game_type() == GameType::RANKED_GAME         ? ctx().localizeText(GameText::Ranked)
                      : game.game_type() == GameType::PRACTICE_GAME ? ctx().localizeText(GameText::PracticeGame)
                                                                    : ctx().localizeText(GameText::UnknownGame)};
          });
    std::ranges::copy(view, std::back_inserter(ctx().scoreboard.table));
}

auto handleUserGames(const Message& msg) -> void
{
    auto userGames = makeMethod<UserGames>(msg);
    if (not userGames) { return; }
    PREF_D();
    ctx().scoreboard.userGames = std::move(*userGames);
    updateScoreboardTable();
}

auto handleLadder(const Message& msg) -> void
{
    auto ladder = makeMethod<Ladder>(msg);
    if (not ladder) { return; }
    ctx().season = ladder->season();
    const auto& allAwards = ladder->awards();
    for (const auto& [playerId, mmr] : ladder->mmr()) {
        const auto awardsIt = allAwards.find(playerId);
        const auto awards = awardsIt != std::end(allAwards) ? awardsIt->second : SeasonAwards{};
        ctx().ladderMmr.insert_or_assign(playerId, mmr);
        ctx().ladderAwards.insert_or_assign(playerId, awards);
        if (not ctx().players.contains(playerId)) { continue; }
        ctx().player(playerId).totalMmr = mmr;
        ctx().player(playerId).awards = awards;
    }
    // it comes after every deal: the standings have changed
    if (ctx().ladderMenu.isVisible) { sendLadderStandingsRequest(); }
}

auto handleLadderStandings(const Message& msg) -> void
{
    auto standings = makeMethod<LadderStandings>(msg);
    if (not standings) { return; }
    ctx().ladderMenu.standings = std::move(*standings);
}

auto handleOpenTalon(const Message& msg) -> void
{
    const auto openTalon = makeMethod<OpenTalon>(msg);
    if (not openTalon) { return; }
    const auto cardName = openTalon->card();
    PREF_DD(cardName);
    ctx().leadSuit = cardSuit(cardName);
    ctx().passGameTalon.push(getCard(cardName));
}

auto handleMiserCards(const Message& msg) -> void
{
    auto miserCards = makeMethod<MiserCards>(msg);
    if (not miserCards) { return; }
    ctx().miserCardsPanel.played = miserCards->played_cards() | rng::to_vector;
    ctx().miserCardsPanel.remaining = miserCards->remaining_cards() | rng::to_vector;
    PREF_DD(ctx().miserCardsPanel.played, ctx().miserCardsPanel.remaining);
    ctx().miserCardsPanel.isVisible = true;
}

auto applyPendingTalonReveal() -> void
{
    if (std::empty(ctx().pendingTalonReveal)) { return; }
    if (ctx().window.GetTime() < ctx().pendingTalonRevealUntil) { return; }
    startPendingTalonTransfer();
}

auto applyPendingLastTrickOrTalon() -> void
{
    if (std::empty(ctx().pendingLastTrickOrTalon)) { return; }
    if (emscripten_get_now() < ctx().pendingLastTrickOrTalonAt) { return; }
    setLastTrickOrTalon(std::move(ctx().pendingLastTrickOrTalon));
    ctx().pendingLastTrickOrTalonAt = 0.0;
}

auto triggerLastTrickOrTalonReveal() -> void
{ ctx().lastTrickOrTalonRevealStartedAt = std::empty(ctx().lastTrickOrTalon) ? 0.0 : emscripten_get_now(); }

auto setLastTrickOrTalon(std::vector<CardNameView> cards) -> void
{
    if (rng::equal(ctx().lastTrickOrTalon, cards)) { return; }
    ctx().lastTrickOrTalonRevealStartedAt = 0.0;
    if (std::empty(ctx().lastTrickOrTalon) || std::empty(cards)) {
        ctx().lastTrickOrTalonTransition.reset();
        ctx().lastTrickOrTalon = std::move(cards);
        triggerLastTrickOrTalonReveal();
        return;
    }
    ctx().lastTrickOrTalonTransition = LastTrickOrTalonTransition{
        .from = ctx().lastTrickOrTalon,
        .to = std::move(cards),
        .startedAt = emscripten_get_now(),
        .durationMs = LastTrickOrTalonFlipDurationMs};
}

// The size of the frame in whole pixels of the window: of the virtual screen at its scale
[[nodiscard]] auto frameSize() -> std::pair<int, int>
{
    return {
        std::max(1, static_cast<int>(std::lround(VirtualW * ctx().scale))),
        std::max(1, static_cast<int>(std::lround(VirtualH * ctx().scale)))};
}

auto updateWindowSize() -> void
{
    EmscriptenFullscreenChangeEvent f;
    emscripten_get_fullscreen_status(&f);
    auto canvasCssW = 0.0;
    auto canvasCssH = 0.0;
    if (emscripten_get_element_css_size("#canvas", &canvasCssW, &canvasCssH) != EMSCRIPTEN_RESULT_SUCCESS) { return; }
    const auto dpr = emscripten_get_device_pixel_ratio();
    ctx().windowWidth = static_cast<int>(canvasCssW * dpr);
    ctx().windowHeight = static_cast<int>(canvasCssH * dpr);
    emscripten_set_canvas_element_size("#canvas", ctx().windowWidth, ctx().windowHeight);
    ctx().window.SetSize(ctx().windowWidth, ctx().windowHeight);
    const auto windowW = static_cast<float>(ctx().windowWidth);
    const auto windowH = static_cast<float>(ctx().windowHeight);
    ctx().scale = std::fminf(windowW / VirtualW, windowH / VirtualH);
    // the frame in whole pixels of the window, where it is shown: drawn at its size (`frameSize`, `updateDrawFrame`)
    const auto [frameW, frameH] = frameSize();
    ctx().offsetX = std::floor((windowW - static_cast<float>(frameW)) * 0.5f);
    ctx().offsetY = std::floor((windowH - static_cast<float>(frameH)) * 0.5f);
    smooth::Feather = 1.f / ctx().scale; // the soft edge of the shapes: a pixel of the window
    r::Mouse::SetOffset(static_cast<int>(-ctx().offsetX), static_cast<int>(-ctx().offsetY));
    r::Mouse::SetScale(1.f / ctx().scale, 1.f / ctx().scale);
}

// clang-format off
#define PREF_METHODS \
    PREF_X(Announcement) \
    PREF_X(AudioSignal) \
    PREF_X(AuthResponse) \
    PREF_X(Avatars) \
    PREF_X(Bidding) \
    PREF_X(ChangeNameResponse) \
    PREF_X(ChangePasswordResponse) \
    PREF_X(DealCards) \
    PREF_X(DealFinished) \
    PREF_X(DecisionOdds) \
    PREF_X(DeleteAccountResponse) \
    PREF_X(FindMatch) \
    PREF_X(Forehand) \
    PREF_X(FriendRequestResponse) \
    PREF_X(Friends) \
    PREF_X(FriendsRequest) \
    PREF_X(GamePauseState) \
    PREF_X(GameState) \
    PREF_X(HowToPlay) \
    PREF_X(Ladder) \
    PREF_X(LadderStandings) \
    PREF_X(LadderVisibility) \
    PREF_X(LeaveParty) \
    PREF_X(LoginResponse) \
    PREF_X(LostOnTime) \
    PREF_X(MakeOffer) \
    PREF_X(MiserCards) \
    PREF_X(OpenTalon) \
    PREF_X(OpenWhistPlay) \
    PREF_X(PartyInvite) \
    PREF_X(CancelPartyInvite) \
    PREF_X(PartyInviteReply) \
    PREF_X(PartyState) \
    PREF_X(PingPong) \
    PREF_X(PlayCard) \
    PREF_X(PlayerConnectionChanged) \
    PREF_X(PlayerJoined) \
    PREF_X(PlayerLeft) \
    PREF_X(PlayerTurn) \
    PREF_X(PlayerUpdated) \
    PREF_X(ReadyCheck) \
    PREF_X(ScoreSheetState) \
    PREF_X(SearchUsersResult) \
    PREF_X(SessionEnded) \
    PREF_X(SetAvatarResponse) \
    PREF_X(SignUpResponse) \
    PREF_X(SpeechBubble) \
    PREF_X(TableOrder) \
    PREF_X(TrickFinished) \
    PREF_X(TurnClock) \
    PREF_X(UserGames) \
    PREF_X(Whisting)
// clang-format on

auto handleDecisionOdds(const Message& msg) -> void
{
    const auto proto = makeMethod<DecisionOdds>(msg);
    if (not proto) { return; }
    if (not isDecisionOddsActive()) { return; }
    if (proto->stage() == GameStage::UNKNOWN
        or proto->stage() != ctx().stage
        or proto->player_id() != ctx().turnPlayerId) {
        return;
    }
    if (proto->stage() == GameStage::TALON_PICKING and not decisionOddsMatchDiscard(proto->discard_cards())) { return; }
    // An empty result ends this wait but doesn't erase odds already received for this decision.
    if (proto->options_size() == 0 and proto->recommended_discard_size() == 0) {
        if (not activeDecisionOdds()) { ctx().decisionOdds.unavailable = true; }
        return;
    }
    auto& odds = ctx().decisionOdds;
    odds.clear();
    odds.playerId = proto->player_id();
    odds.stage = proto->stage();
    odds.measure = proto->measure();
    odds.options.reserve(static_cast<std::size_t>(proto->options_size()));
    for (const auto& opt : proto->options()) {
        odds.options.push_back(
            DecisionOddsOptionState{
                .key = std::string{opt.key()}, .percent = opt.percent(), .best = opt.best(), .reason = opt.reason()});
    }
    for (const auto& cardName : proto->discard_cards()) { odds.discardCards.push_back(getCard(cardName).name); }
    for (const auto& cardName : proto->recommended_discard()) {
        odds.recommendedDiscard.push_back(getCard(cardName).name);
    }
    odds.recommendedDiscardContract = proto->recommended_discard_contract();
}

auto dispatchMessage(const Message& msg) -> void
{
    const auto& method = msg.method();
#define PREF_X(PREF_MSG_NAME)                                                                                          \
    if (method == std::string_view{#PREF_MSG_NAME}) { return handle##PREF_MSG_NAME(msg); }
    PREF_METHODS;
#undef PREF_X
    PREF_W("error: unknown {}", PREF_V(method));
}

// Bots don't wait for the animations. Keep the table's gameplay in wire order and let each play land before
// the next one starts. In particular a new trick can't write to cardsOnTable until the old one is collected.
[[nodiscard]] auto isPracticeReplayMessage(const std::string_view method) -> bool
{
    static constexpr auto methods = std::array<std::string_view, 16>{
        "Bidding",
        "DealCards",
        "DealFinished",
        "DecisionOdds",
        "Forehand",
        "GameState",
        "HowToPlay",
        "MakeOffer",
        "MiserCards",
        "OpenTalon",
        "OpenWhistPlay",
        "PlayCard",
        "PlayerLeft",
        "PlayerTurn",
        "TrickFinished",
        "Whisting"};
    return rng::contains(methods, method);
}

[[nodiscard]] auto isPracticeLobbyMessage(const Message& msg) -> bool
{
    if (msg.method() == "PartyState") {
        const auto state = makeMethod<PartyState>(msg);
        return state and state->kind() == PartyKind::PARTY and state->error().empty();
    }
    static constexpr auto methods = std::array<std::string_view, 8>{
        "CancelPartyInvite",
        "PartyInvite",
        "PartyInviteReply",
        "PlayerConnectionChanged",
        "PlayerJoined",
        "PlayerLeft",
        "PlayerUpdated",
        "ReadyCheck"};
    return not ctx().practiceReplay.lobbyMessages.empty() and rng::contains(methods, std::string_view{msg.method()});
}

auto updatePracticeReplay() -> void
{
    if (not isPractice() or not ctx().isLoggedIn or not ctx().ws or not cardPackReady(isAtlasDeck())) { return; }
    auto& replay = ctx().practiceReplay;
    const auto now = emscripten_get_now();
    if (now < replay.resumeAt) { return; }
    if (replay.finishedTrick) {
        collectTrick(*replay.finishedTrick);
        replay.finishedTrick.reset();
        return;
    }
    const auto isAnimating = [&] {
        return (not ctx().isGameStarted and not ctx().myPlayer().hand.empty()) // before the first deal animation
            or ctx().isGameFreezed
            or isInitialDealAnimating()
            or isPassGameTalonAnimating() // even before the first frame of a newly revealed card
            or not std::empty(ctx().movingCards)
            or not std::empty(ctx().pendingTalonReveal)
            or isTalonTransferAnimating()
            or not std::empty(ctx().talonDiscards);
    };
    while (not std::empty(replay.messages) and not isAnimating()) {
        const auto proposalUntil = ctx().offerPopUp.botProposalUntil;
        if (now < proposalUntil and replay.messages.front().method() == "MakeOffer") {
            const auto answer = makeMethod<MakeOffer>(replay.messages.front());
            if (answer and isSpectatedBotReply(*answer)) {
                replay.resumeAt = proposalUntil;
                return;
            }
        }
        const auto msg = std::move(replay.messages.front());
        replay.messages.pop_front();
        dispatchMessage(msg);
        if (msg.method() == "DealFinished") {
            // If the server's next deal is already queued, don't overwrite the results before they're drawn.
            if (not ctx().isGameOver) {
                const auto holdMs = ctx().offerStatusMessage.text != GameText::None ? DealNoticeMs + DealScoreSheetMs
                                                                                    : DealScoreSheetMs;
                replay.resumeAt = now + holdMs;
            }
            return;
        }
        // A bot's acceptance uses the same replay hold so settlement can't clear the caption in this frame.
        if (now < replay.resumeAt) { return; }
    }
    if (replay.messages.empty()
        and not replay.lobbyMessages.empty()
        and not isAnimating()
        and (not ctx().isGameOver or replay.lobbyDismissed)) {
        // The first message resets PracticeReplay as it installs the new party, so move the messages out first.
        for (const auto& msg : std::exchange(replay.lobbyMessages, {})) { dispatchMessage(msg); }
    }
}

auto setupWebsocket() -> void;

auto onWsOpen(
    [[maybe_unused]] const int eventType,
    [[maybe_unused]] const EmscriptenWebSocketOpenEvent* event,
    [[maybe_unused]] void* ud) -> EM_BOOL
{
    if (ctx().signUp.isPending) {
        // before the token of whoever was logged in here: it is another user who signs up
        sendSignUpRequest();
        return EM_TRUE;
    }
    const auto acceptTerms = std::exchange(ctx().acceptTermsOnLogin, false);
    // a password typed is a login with it: the token may be of another user or no longer valid
    if (std::empty(ctx().password) and not std::empty(ctx().myPlayerId) and not std::empty(ctx().authToken)) {
        // TODO: draw Enter Screen (no password) instead of Login Screen when auth token is in place and
        // replace `ctx().password.clear()` with `assert(std::empty(ctx().password))`
        ctx().password.clear();
        sendAuthRequest(acceptTerms);
        return EM_TRUE;
    }
    assert(not std::empty(ctx().myPlayerName));
    assert(not std::empty(ctx().password));
    sendLoginRequest(acceptTerms);
    return EM_TRUE;
}

auto onWsMessage(
    [[maybe_unused]] const int eventType, const EmscriptenWebSocketMessageEvent* event, [[maybe_unused]] void* ud)
    -> EM_BOOL
{
    assert(event);
    if (auto msg = makeMessage(*event)) {
        if (isPractice()
            and ctx().lobbyAction != Context::LobbyAction::LeavePractice
            and isPracticeLobbyMessage(*msg)) {
            ctx().practiceReplay.lobbyMessages.push_back(std::move(*msg));
        } else if (
            isPractice() and not ctx().practiceReplay.awaitingSnapshot and isPracticeReplayMessage(msg->method())) {
            if (ctx().practiceReplay.lobbyMessages.empty()) {
                ctx().practiceReplay.messages.push_back(std::move(*msg));
            }
        } else {
            // In particular a pause or rejected action must reach the input handler without replay delay.
            dispatchMessage(*msg);
        }
    }
    return EM_TRUE;
}

auto onWsError(
    [[maybe_unused]] const int eventType,
    [[maybe_unused]] const EmscriptenWebSocketErrorEvent* event,
    [[maybe_unused]] void* ud) -> EM_BOOL
{
    assert(event);
    return EM_TRUE;
}

auto onWsClosed([[maybe_unused]] const int eventType, const EmscriptenWebSocketCloseEvent* e, [[maybe_unused]] void* ud)
    -> EM_BOOL
{
    PREF_I("wasClean: {}, code: {}, reason: {}", e->wasClean, getCloseReason(e->code), e->reason);
    emscripten_websocket_delete(ctx().ws);
    ctx().ws = 0;
    voiceSignalingReady = false;
    teardownAudioEngine();
    ctx().lobbyAction = Context::LobbyAction::None;
    ctx().practiceReplay = {};
    ctx().sound.withoutDecisionSounds();
    std::erase_if(ctx().friendsPanel.invited, [](const auto& entry) {
        return entry.second.kind == PartyInviteKind::JOIN_REQUEST;
    });
    std::erase_if(ctx().partyPopUp.invitations, [](const PartyInvitation& item) {
        return item.kind == PartyInviteKind::JOIN_REQUEST;
    });
    auto& pause = ctx().gamePause;
    pause.needsSnapshot = pause.hasState;
    pause.suppressActionRelease = true;
    pause.pressedId.reset();
    ctx().gameInput = {};
    // no answer will come: the server is down or can't be reached
    if (ctx().signUp.isPending) { failSignUp(GameText::ServerIsUnavailable); }
    // a login that waits for the terms of use: the server closes the connection after asking for them
    if (not ctx().isLoggedIn and not ctx().loginTerms.isVisible and (ctx().isLoginPending or ctx().isLoginInProgress)) {
        ctx().isLoginInProgress = false; // the login window is shown again
        failLogin(GameText::ServerIsUnavailable);
    }
    // the session is somebody else's now, or an administrator has ended it (told by `SessionEnded` before): the
    // client doesn't come back by itself
    if (e->wasClean
        and getCloseReason(e->code) == "Policy violation"
        and (std::strcmp(e->reason, "Another tab connected") == 0 or std::strcmp(e->reason, "Session ended") == 0)) {
        ctx().isLoggedIn = false;
        ctx().logoutMessage.isVisible = false;
        teardownAudioEngine();
        clearGamePause();
        ++ctx().gameEpoch; // the seat is lost: nothing of its game is waited for anymore
        ctx().sound.withoutTableSounds();
        return EM_TRUE;
    }
    // a message of a practice game didn't reach the client (`OutOfSyncReason` of the server): it comes back at once and
    // is sent the whole state
    if (e->wasClean and std::strcmp(e->reason, "Out of sync") == 0 and ctx().isLoggedIn) {
        waitFor(100ms, [] { setupWebsocket(); });
        return EM_TRUE;
    }
    // TODO: draw error message: e.g., server is down, etc.
    if (not e->wasClean and ctx().isLoggedIn) {
        waitFor(2s, [] { setupWebsocket(); });
        // TODO: stop reconnection attempts at some point
    }
    return EM_TRUE;
}

auto setupWebsocket() -> void
{
    PREF_I("url: {}", ctx().url);
    if (ctx().ws != 0) {
        PREF_D("ws is already connected");
        onWsOpen(0, nullptr, nullptr);
        return;
    }
    if (not emscripten_websocket_is_supported()) {
        PREF_W("ws is not supported");
        return;
    }
    EmscriptenWebSocketCreateAttributes attr = {};
    attr.url = ctx().url.c_str();
    attr.protocols = nullptr;
    attr.createOnMainThread = EM_TRUE;
    ctx().ws = emscripten_websocket_new(&attr);
    if (ctx().ws <= 0) {
        PREF_W("Failed to create WebSocket");
        return;
    }
    emscripten_websocket_set_onopen_callback(ctx().ws, nullptr, onWsOpen);
    emscripten_websocket_set_onmessage_callback(ctx().ws, nullptr, onWsMessage);
    emscripten_websocket_set_onerror_callback(ctx().ws, nullptr, onWsError);
    emscripten_websocket_set_onclose_callback(ctx().ws, nullptr, onWsClosed);
}

auto setFont(const r::Font& font) -> void
{
    GuiSetFont(font);
    GuiSetStyle(DEFAULT, TEXT_SIZE, static_cast<int>(fontSize(font)));
}

auto setDefaultFont() -> void
{ setFont(ctx().fontM); }

auto withGuiFont(const r::Font& font, std::invocable auto draw) -> auto
{
    setFont(font);
    const auto _ = gsl::finally([&] { setDefaultFont(); });
    return draw();
}

// The colors the client adds to those of a scheme: green (the turn, a win, a good connection), yellow (a turn running
// out, a draw) and red (a loss, a turn over). Each is readable on the background of its scheme (a contrast of 3 at
// least), and they stay apart from each other and from its bonus color (bonusColor). Dracula's are the colors of
// Dracula.
struct SchemeAccents {
    std::string_view scheme;
    ::Color green;
    ::Color yellow;
    ::Color red;
};

inline constexpr auto schemeAccents = std::array{
    SchemeAccents{"dracula", {80, 250, 123, 255}, {255, 184, 108, 255}, {255, 85, 85, 255}},
    SchemeAccents{"amber", {143, 209, 106, 255}, {255, 215, 94, 255}, {255, 95, 86, 255}},
    // a light background: darker colors
    SchemeAccents{"bluish", {25, 110, 52, 255}, {168, 100, 0, 255}, {198, 40, 40, 255}},
    SchemeAccents{"cyber", {62, 224, 143, 255}, {255, 188, 81, 255}, {255, 90, 90, 255}},
    SchemeAccents{"dark", {111, 220, 122, 255}, {245, 192, 69, 255}, {255, 97, 97, 255}},
    SchemeAccents{"genesis", {124, 207, 122, 255}, {232, 180, 80, 255}, {236, 98, 98, 255}},
    // a yellower green, as the greens of the scheme
    SchemeAccents{"jungle", {159, 220, 106, 255}, {240, 200, 96, 255}, {245, 106, 90, 255}},
    SchemeAccents{"lavanda", {142, 240, 160, 255}, {255, 212, 121, 255}, {255, 133, 133, 255}},
};

[[nodiscard]] auto currentSchemeAccents() -> const SchemeAccents&
{
    const auto it = rng::find(schemeAccents, ctx().settingsMenu.loadedColorScheme, &SchemeAccents::scheme);
    return it != schemeAccents.end() ? *it : schemeAccents.front();
}

[[nodiscard]] auto redColor() -> r::Color
{ return currentSchemeAccents().red; }

[[nodiscard]] auto greenColor() -> r::Color
{ return currentSchemeAccents().green; }

[[nodiscard]] auto yellowColor() -> r::Color
{ return currentSchemeAccents().yellow; }

[[maybe_unused]] auto drawDebugDot(const r::Vector2& pos, const std::string_view text) -> void
{
    pos.DrawCircle(5, redColor());
    ctx().fontS.DrawText(std::string{text}, pos, ctx().fontSizeS(), FontSpacing, r::Color::Black());
}

[[maybe_unused]] auto drawDebugVertLine(const float x, const std::string_view text) -> void
{
    r::Vector2{x, 0.f}.DrawLine({x, VirtualH}, 1, redColor());
    ctx().fontS.DrawText(std::string{text}, {x, VirtualH * 0.5f}, ctx().fontSizeS(), FontSpacing, r::Color::Black());
}

[[maybe_unused]] auto drawDebugHorzLine(const float y, const std::string_view text) -> void
{
    r::Vector2{0.f, y}.DrawLine({VirtualW, y}, 1, redColor());
    ctx().fontS.DrawText(std::string{text}, {VirtualW * 0.5f, y}, ctx().fontSizeS(), FontSpacing, r::Color::Black());
}

auto drawSmoothAngledLine(const r::Vector2 start, const r::Vector2 end, const float thickness, const Color color)
    -> void
{ smooth::line(start, end, thickness, color); }

[[nodiscard]] auto centeredGuiLabelBounds(const r::Vector2& anchor, const r::Vector2& size) -> r::Rectangle
{
    const auto shift = VirtualH / 135.f;
    return {
        anchor.x - size.x * 0.5f - (shift * 0.5f), // shift left to center and add left padding
        anchor.y - size.y * 0.5f - (shift * 0.5f), // shift up to center and add top padding
        size.x + shift, // width = text + left + right padding
        size.y + shift // height = text + top + bottom padding
    };
}

auto drawGuiLabelCentered(const std::string& text, const r::Vector2& anchor) -> void
{ GuiLabel(centeredGuiLabelBounds(anchor, measureGuiText(text)), text.c_str()); }

auto drawGuiLabelAnimatedScale(
    const std::string& text, const r::Rectangle& bounds, const float scaleX, const float scaleY) -> void
{
    const auto clampedScaleX = std::clamp(scaleX, 0.0f, 1.0f);
    const auto clampedScaleY = std::clamp(scaleY, 0.0f, 1.0f);
    if (clampedScaleX <= 0.0f || clampedScaleY <= 0.0f) { return; }
    const auto draw = [&] { GuiLabel(bounds, text.c_str()); };
    if (clampedScaleX >= 0.999f && clampedScaleY >= 0.999f) {
        draw();
        return;
    }
    const auto visibleWidth = bounds.width * clampedScaleX;
    const auto visibleHeight = bounds.height * clampedScaleY;
    const auto scissorX = bounds.x + (bounds.width - visibleWidth) * 0.5f;
    const auto scissorY = bounds.y + (bounds.height - visibleHeight) * 0.5f;
    beginClip(
        static_cast<int>(std::floor(scissorX)),
        static_cast<int>(std::floor(scissorY)),
        std::max(1, static_cast<int>(std::ceil(visibleWidth))),
        std::max(1, static_cast<int>(std::ceil(visibleHeight))));
    draw();
    EndScissorMode();
}

auto drawRectangleWithBorder(const r::Rectangle& rect, const r::Color& fillColor, const r::Color& borderColor) -> void
{
    rect.Draw(fillColor);
    rect.DrawLines(borderColor, getGuiButtonBorderWidth());
}

inline constexpr auto RoundedButtonRadius = 15.f;

auto drawRoundedButtonSurface(
    const r::Rectangle& bounds, const Color fill, const Color border, const float leftRadius, const float rightRadius)
    -> void
{
    smooth::fillConvexPolygon(smooth::roundedRectanglePoints(bounds, leftRadius, rightRadius), fill);
    strokeInsetRoundedRectangle(bounds, leftRadius, rightRadius, std::min(getGuiButtonBorderWidth(), 2.f), border);
}

auto drawRoundedButtonSurface(const r::Rectangle& bounds, const Color fill, const Color border) -> void
{
    const auto radius = std::min(RoundedButtonRadius, std::min(bounds.width, bounds.height) * 0.5f);
    drawRoundedButtonSurface(bounds, fill, border, radius, radius);
}

[[nodiscard]] auto guiButtonState(const r::Rectangle& bounds) -> GuiState
{
    auto state = GuiGetState();
    if (state != STATE_DISABLED
        and not GuiIsLocked()
        and not guiControlExclusiveMode
        and CheckCollisionPointRec(guiMousePosition(), bounds)) {
        state = IsMouseButtonDown(MOUSE_LEFT_BUTTON) ? STATE_PRESSED : STATE_FOCUSED;
    }
    return static_cast<GuiState>(state);
}

[[nodiscard]] auto actionButtonFill(const Color accent, const bool isHovered, const bool isHeld) -> Color
{
    // Soften the scheme's accent without making the idle button much darker.
    const auto gray
        = static_cast<unsigned char>(std::lround(0.2126f * accent.r + 0.7152f * accent.g + 0.0722f * accent.b));
    const auto idleAccent = ColorLerp(accent, Color{gray, gray, gray, accent.a}, 0.30f);
    const auto fill = ColorLerp(readableTextToward(idleAccent, BLACK, luminance(WHITE)), idleAccent, 0.16f);
    return isHovered ? ColorLerp(fill, BLACK, isHeld ? 0.22f : 0.10f) : fill;
}

[[nodiscard]] auto actionButtonBorder(const Color fill) -> Color
{ return ColorLerp(fill, BLACK, 0.16f); }

template<std::invocable Draw>
auto withRoundedControl(const r::Rectangle& bounds, const int control, const GuiState state, Draw&& draw)
{
    const auto base = BASE_COLOR_NORMAL + 3 * static_cast<int>(state);
    const auto border = BORDER_COLOR_NORMAL + 3 * static_cast<int>(state);
    drawRoundedButtonSurface(
        bounds, GuiFade(getGuiColor(control, base), guiAlpha), GuiFade(getGuiColor(control, border), guiAlpha));
    return withGuiStyle(control, base, 0, [&] { return withGuiStyle(control, border, 0, std::forward<Draw>(draw)); });
}

// For buttons whose action has its own sound, or whose caller has more checks before accepting the click.
[[nodiscard]] auto drawRoundedButtonInput(const r::Rectangle& bounds, const char* text) -> bool
{
    // Match the bundled GuiButton's state for painting only; raygui still owns the hitbox, text and click.
    return withRoundedControl(bounds, BUTTON, guiButtonState(bounds), [&] { return GuiButton(bounds, text) != 0; });
}

[[nodiscard]] auto drawRoundedButton(const r::Rectangle& bounds, const char* text, const UiSound sound) -> bool
{ return withClickSound(drawRoundedButtonInput(bounds, text), sound); }

auto drawRoundedToggle(const r::Rectangle& bounds, const char* text, bool& active) -> void
{
    auto state = guiButtonState(bounds);
    // GuiToggle paints the returned-to-normal selection on the release frame.
    const auto released = state == STATE_FOCUSED
        and not GuiIsLocked()
        and not guiControlExclusiveMode
        and CheckCollisionPointRec(guiMousePosition(), bounds)
        and IsMouseButtonReleased(MOUSE_LEFT_BUTTON);
    if (released) { state = STATE_NORMAL; }
    if (state == STATE_NORMAL and (active != released)) { state = STATE_PRESSED; }
    withRoundedControl(bounds, TOGGLE, state, [&] { GuiToggle(bounds, text, &active); });
}

namespace roundedWindowUi {

using layout::Gap;
using layout::Pad;
using layout::PanelHeadingH;
using layout::PanelPad;

template<std::invocable Draw>
auto withoutGuiPaint(Draw&& draw) -> decltype(auto)
{
    const auto previousAlpha = guiAlpha;
    const auto _ = gsl::finally([previousAlpha] { GuiSetAlpha(previousAlpha); });
    GuiSetAlpha(0.f);
    return std::invoke(std::forward<Draw>(draw));
}

struct ControlPaint {
    Color fill;
    Color border;
    Color text;
};

struct Palette {
    Color background;
    Color line;
    Color heading;
    ControlPaint title;
};

[[nodiscard]] auto currentPalette() -> Palette;
[[nodiscard]] auto drawPanel(const r::Rectangle& box, GameText heading, const Palette& palette) -> r::Rectangle;

auto surface(
    const r::Rectangle& box,
    float leftRadius,
    float rightRadius,
    Color fill,
    Color border = BLANK,
    float borderWidth = 1.5f) -> void;
auto surface(const r::Rectangle& box, float radius, Color fill, Color border = BLANK, float borderWidth = 1.5f) -> void;
[[nodiscard]] auto drawSwitch(WindowId id, const r::Rectangle& row, GameText text, bool& isOn, bool isEnabled = true)
    -> bool;
[[nodiscard]] auto drawSceneSwitch(
    const r::Rectangle& row, GameText text, bool& isOn, GameText onNote = GameText::None, bool isEnabled = true)
    -> bool;

auto label(
    const r::Rectangle& box,
    const std::string& text,
    const Color color,
    const bool centered = false,
    const r::Font& font = ctx().fontS,
    const float fontScale = 1.f,
    const float spacing = FontSpacing) -> void
{
    const auto size = fontSize(font) * fontScale;
    const auto width = font.MeasureText(text, size, spacing).x;
    const auto fit = std::min(1.f, box.width / std::max(1.f, width));
    const auto x = centered ? box.x + (box.width - width * fit) * 0.5f : box.x;
    font.DrawText(text, {x, box.y + (box.height - size * fit) * 0.5f}, size * fit, spacing * fit, color);
}

auto drawGroup(const r::Rectangle& box, const std::string& title) -> void
{
    // Keep the title straddling the top edge, like GuiGroupBox, and keep all the content offsets unchanged.
    constexpr auto titleInset = 16.f;
    const auto disabled = GuiGetState() == STATE_DISABLED;
    const auto color = disabled ? getGuiColor(BORDER_COLOR_DISABLED) : getGuiColor(LINE_COLOR);
    const auto background = getGuiColor(BACKGROUND_COLOR);
    surface(box, 15.f, background, color);
    const auto titleH = getGuiTextSize();
    const auto titleW = std::min(static_cast<float>(GetTextWidth(title.c_str())) + 2.f, box.width - titleInset * 2.f);
    const auto titleBox = r::Rectangle{box.x + titleInset, box.y - titleH * 0.5f, titleW, titleH};
    r::Rectangle{titleBox.x - 4.f, titleBox.y, titleBox.width + 8.f, titleBox.height}.Draw(background);
    const auto ink = disabled ? color : contrastingInk(color, background);
    GuiDrawText(title.c_str(), titleBox, TEXT_ALIGN_LEFT, ink);
}

auto drawScrollRail(const r::Rectangle& track, const r::Rectangle& thumb, const GuiState state) -> void
{
    const auto radius = std::min(track.width, track.height) * 0.5f;
    surface(track, radius, getGuiColor(BUTTON, BASE_COLOR_NORMAL));
    surface(thumb, radius, getGuiColor(SLIDER, BORDER_COLOR_NORMAL + 3 * static_cast<int>(state)));
}

enum class CloseButton { Enabled, Hidden, Disabled };

[[nodiscard]] auto titleWidth(const std::string& title) -> float;

auto drawChrome(
    WindowId id,
    const r::Rectangle& box,
    const std::string& title,
    const char* icon = nullptr,
    CloseButton close = CloseButton::Enabled,
    const Palette* colors = nullptr) -> bool;

auto drawChrome(
    const WindowId id,
    const r::Rectangle& box,
    const GameText title,
    const char* icon = nullptr,
    const CloseButton close = CloseButton::Enabled,
    const Palette* colors = nullptr) -> bool
{ return drawChrome(id, box, ctx().localizeText(title), icon, close, colors); }

// A back button over the badge of a window drawn by `drawChrome`, for a window opened from another one (the profile
// from the settings): true when it is clicked
[[nodiscard]] auto drawBackButton(WindowId id, const r::Rectangle& box, bool isEnabled) -> bool;

[[nodiscard]] auto messageArea(const r::Rectangle& box) -> r::Rectangle
{
    constexpr auto pad = layout::Pad;
    constexpr auto buttonH = layout::ControlH;
    return {box.x + pad, box.y + HeaderH + pad, box.width - 2.f * pad, box.height - HeaderH - 3.f * pad - buttonH};
}

[[nodiscard]] auto messageLineHeight() noexcept -> float
{ return ctx().fontSizeS(); }

auto drawMessageLabel(r::Rectangle area, const std::string& message) -> void
{
    withGuiStyle(LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER, [&] {
        const auto breaks = rng::count(message, '\n');
        if (breaks == 0) {
            GuiLabel(area, message.c_str());
            return;
        }
        // Center the block but set each row ourselves, rather than using raygui's multiline spacing.
        const auto lineH = messageLineHeight();
        area.y -= lineH * static_cast<float>(breaks) * 0.5f;
        for (auto&& part : message | rv::split('\n')) {
            const auto line = part | ToString;
            GuiLabel(area, line.c_str());
            area.y += lineH;
        }
    });
}

// Keep the chrome, buttons and result codes (-1 idle, 0 close, 1 onward for buttons) for any message body.
[[nodiscard]] auto drawMessageBoxBody(
    const WindowId id,
    const r::Rectangle& box,
    const GameText title,
    const std::string& buttons,
    const char* icon,
    std::invocable<const r::Rectangle&> auto drawMessage) -> int
{
    constexpr auto pad = layout::Pad;
    constexpr auto buttonH = layout::ControlH;
    auto clicked = drawChrome(id, box, title, icon) ? 0 : PREF_NO_CLICK;
    if (clicked == 0) { return clicked; }
    drawMessage(messageArea(box));

    auto count = 0;
    const auto texts = GuiTextSplit(buttons.c_str(), ';', &count, nullptr);
    if (count == 0) { return clicked; }
    const auto buttonW = (box.width - pad * 2.f - Gap * static_cast<float>(count - 1)) / static_cast<float>(count);
    auto button = r::Rectangle{box.x + pad, box.y + box.height - buttonH - pad, buttonW, buttonH};
    withGuiStyle(BUTTON, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER, [&] {
        for (auto i = 0; i < count; ++i) {
            if (drawRoundedButton(button, texts[i], i == 0 ? UiSound::Confirm : UiSound::Cancel)) { clicked = i + 1; }
            button.x += button.width + Gap;
        }
    });
    return clicked;
}

[[nodiscard]] auto drawMessageBox(
    const WindowId id,
    const r::Rectangle& box,
    const GameText title,
    const std::string& message,
    const std::string& buttons,
    const char* icon = nullptr) -> int
{
    return drawMessageBoxBody(
        id, box, title, buttons, icon, [&](const r::Rectangle& area) { drawMessageLabel(area, message); });
}

} // namespace roundedWindowUi

auto drawRectangleRoundedWithBorder(
    const r::Rectangle& rect,
    const float roundness,
    const float thick = getGuiButtonBorderWidth(),
    const r::Color& fillColor = getGuiColor(BASE_COLOR_NORMAL),
    const r::Color& borderColor = getGuiColor(BORDER_COLOR_NORMAL)) -> void
{
    const auto fillRect = rect + thick;
    smooth::fillRoundedRectangle(fillRect, roundness, fillColor);
    smooth::strokeRoundedRectangle(rect, roundness, thick, borderColor);
}

// Where the tail of a speech bubble points from it: to the left (the bubble is at the right of the speaker), to the
// right, or down (the bubble is above the speaker, the player's own, whose cards are beside them).
enum class BubbleTail { Left, Right, Down };

// A bubble with its tail down stays above bottomY, its tail longer to reach the tip (the player's own: over their
// cards)
auto drawSpeechBubbleText(
    const r::Vector2 p3,
    const std::string& text,
    const BubbleTail tail,
    const float bottomY = std::numeric_limits<float>::max()) -> void
{
    using enum BubbleTail;
    static constexpr auto roundness = 0.7f;
    const auto fontSize = ctx().fontSizeM();
    const auto textSize = ctx().fontM.MeasureText(text.c_str(), fontSize, FontSpacing);
    const auto padding = textSize.y * 0.5f;
    const auto bubbleWidth = textSize.x + padding * 2.f;
    const auto bubbleHeight = textSize.y + padding * 2.f;
    const auto tailLength = textSize.y;
    // a tail down is as wide as one to a side is high, and clear of the rounded corner at the left of the bubble
    const auto tailBase = bubbleHeight * 0.33f;
    const auto cornerRadius = bubbleHeight * roundness * 0.5f;
    const auto pos = std::invoke([&] {
        switch (tail) {
        case Left: return r::Vector2{p3.x + tailLength, p3.y - bubbleHeight * 0.5f};
        case Right: return r::Vector2{p3.x - tailLength - bubbleWidth, p3.y - bubbleHeight * 0.5f};
        case Down:
            return r::Vector2{
                std::max(BorderMargin, p3.x - tailBase * 0.5f - cornerRadius),
                std::min(p3.y - tailLength, bottomY) - bubbleHeight};
        }
        std::unreachable();
    });
    const auto rect = r::Rectangle{pos.x, pos.y, bubbleWidth, bubbleHeight};

    const auto [p1, p2] = std::invoke([&] -> std::pair<r::Vector2, r::Vector2> {
        const auto bottom = rect.y + rect.height;
        switch (tail) {
        case Left: return {{rect.x, rect.y + bubbleHeight * 0.66f}, {rect.x, rect.y + bubbleHeight * 0.33f}};
        case Right:
            return {
                {rect.x + rect.width, rect.y + bubbleHeight * 0.66f},
                {rect.x + rect.width, rect.y + bubbleHeight * 0.33f}};
        case Down: return {{p3.x - tailBase * 0.5f, bottom}, {p3.x + tailBase * 0.5f, bottom}};
        }
        std::unreachable();
    });
    const auto colorBorder = getGuiColor(BORDER_COLOR_NORMAL);
    const auto colorBackground = getGuiColor(BASE_COLOR_NORMAL);
    const auto colorText = getGuiColor(TEXT_COLOR_NORMAL);
    const auto thick = getGuiButtonBorderWidth();
    drawRectangleRoundedWithBorder(rect, roundness);
    // the tail covers the border where it meets the bubble: it goes on into the bubble along its sides, so that its
    // soft edge is over the fill and not over the border
    const auto extended = [&](const r::Vector2 p) {
        const auto length = tail == Down ? p.y - p3.y : p.x - p3.x;
        const auto k = 1.f + thick * 2.f / std::max(1.f, std::abs(length));
        return r::Vector2{p3.x + (p.x - p3.x) * k, p3.y + (p.y - p3.y) * k};
    };
    smooth::fillTriangle(extended(p1), extended(p2), p3, colorBackground);
    smooth::line(p3, p1, thick, colorBorder);
    smooth::line(p3, p2, thick, colorBorder);
    ctx().fontM.DrawText(text.c_str(), {rect.x + padding, rect.y + padding}, fontSize, FontSpacing, colorText);
}

auto drawWelcomeScreen() -> float
{
    if (ctx().isGameStarted) { return {}; }
    // Match the wordmark styling in client/web/preferans-logo.css, regardless of the UI theme.
    const auto title = ctx().localizeText(GameText::Preferans);
    static constexpr auto proScale = 0.42f;
    static constexpr auto proGap = 12.0f;
    const auto titleFontSize = ctx().fontSizeL();
    const auto proFontSize = titleFontSize * proScale;
    const auto proText = "PRO";
    const auto titleSize = ctx().fontL.MeasureText(title, titleFontSize, FontSpacing);
    const auto proSize = ctx().fontM.MeasureText(proText, proFontSize, FontSpacing);
    const auto totalWidth = titleSize.x + proGap + proSize.x;
    const auto x = (VirtualW - totalWidth) * 0.5f;
    const auto y = VirtualH / 54.f;
    const auto titlePos = r::Vector2{x, y};
    const auto proPos = r::Vector2{x + titleSize.x + proGap, y + titleFontSize * 0.14f};
    // The light scheme needs dark lettering, not the white wordmark on a pale blue fill.
    const auto isLight = ctx().settingsMenu.loadedColorScheme == "bluish";
    const auto textColor = isLight ? getGuiColor(LABEL, TEXT_COLOR_NORMAL) : r::Color{248, 248, 248, 255};
    const auto shadowTint = isLight ? getGuiColor(BORDER_COLOR_NORMAL) : r::Color{189, 147, 249, 255};
    const auto proColor = isLight ? yellowColor() : r::Color{255, 184, 108, 255};
    static constexpr auto underlineThickness = 4.5f;
    static constexpr auto underlineOffsetY = 5.0f;
    static constexpr auto underlineAngle = 2.83f * std::numbers::pi_v<float> / 180.f;
    static constexpr auto underlineInsetX = 1.0f;
    static constexpr auto underlineExtraWidth = 4.0f;
    const auto underlineStartX = proPos.x - underlineInsetX;
    const auto underlineEndX = proPos.x + proSize.x + underlineExtraWidth;
    const auto underlineRise = (underlineEndX - underlineStartX) * std::tan(underlineAngle);

    ctx().fontL.DrawText(title, titlePos + 4.0f, titleFontSize, FontSpacing, Fade(shadowTint, 0.45f));
    ctx().fontL.DrawText(title, titlePos, titleFontSize, FontSpacing, textColor);
    ctx().fontM.DrawText(proText, proPos + 3.0f, proFontSize, FontSpacing, Fade(proColor, 0.4f));
    ctx().fontM.DrawText(proText, proPos, proFontSize, FontSpacing, proColor);
    drawSmoothAngledLine(
        {underlineStartX, proPos.y + proSize.y + underlineOffsetY},
        {underlineEndX, proPos.y + proSize.y + underlineOffsetY - underlineRise},
        underlineThickness,
        Fade(proColor, 0.85f));
    ctx().titleBottom = y + titleSize.y;
    return ctx().titleBottom;
}

// A tooltip next to the mouse, kept inside the window. Returns the origin of its content.
[[nodiscard]] auto drawTooltipSurface(const r::Vector2& contentSize, const r::Vector2& mousePos) -> r::Vector2
{
    static constexpr auto padding = 8.f;
    static constexpr auto shift = 12.f;
    static constexpr auto margin = 4.f;
    const auto rect = r::Rectangle{
        std::min(mousePos.x + shift, VirtualW - contentSize.x - padding * 2.f - margin),
        std::min(mousePos.y + shift, VirtualH - contentSize.y - padding * 2.f - margin),
        contentSize.x + padding * 2.f,
        contentSize.y + padding * 2.f,
    };
    roundedWindowUi::surface(rect, 10.f, getGuiColor(BASE_COLOR_NORMAL), getGuiColor(BORDER_COLOR_NORMAL));
    return {rect.x + padding, rect.y + padding};
}

auto drawTooltip(const std::string& text, const r::Vector2& mousePos) -> void
{
    const auto textSize = ctx().fontS.MeasureText(text, ctx().fontSizeS(), FontSpacing);
    ctx().fontS.DrawText(
        text,
        drawTooltipSurface(textSize, mousePos),
        ctx().fontSizeS(),
        FontSpacing,
        getGuiColor(LABEL, TEXT_COLOR_NORMAL));
}

auto drawAwardsTooltip(const TooltipRequest& tooltip, const r::Vector2& mousePos) -> void;

// The tooltip requested during the frame is drawn last, so that nothing covers it, once the mouse has rested on what
// has it (see `TooltipTiming`)
auto drawPendingTooltip() -> void
{
    static constexpr auto showDelay = 0.25; // seconds of the mouse at rest
    static constexpr auto reshowWithin = 0.3; // seconds after one went away, the next one shows at once
    static constexpr auto restRadius = 6.f; // the mouse moving less still rests (virtual pixels)
    auto& timing = ctx().tooltipTiming;
    auto tooltip = std::exchange(ctx().tooltip, TooltipRequest{});
    const auto now = ctx().window.GetTime();
    const auto mousePos = r::Mouse::GetPosition();
    const auto hide = [&] {
        if (timing.isShown) { timing.hiddenAt = now; }
        timing.isShown = false;
    };
    if (std::empty(tooltip.text)) {
        hide();
        timing.request = TooltipRequest{};
        return;
    }
    const auto isPressed = r::Mouse::IsButtonDown(MOUSE_BUTTON_LEFT)
        or r::Mouse::IsButtonDown(MOUSE_BUTTON_RIGHT)
        or r::Mouse::IsButtonDown(MOUSE_BUTTON_MIDDLE);
    if (isPressed) {
        timing.isShown = false; // and not shown at once after it
        timing.hiddenAt = -1.0;
        timing.restPos = mousePos;
        timing.restSince = now;
    } else if (timing.request != tooltip) {
        const auto isWarm = timing.isShown or (timing.hiddenAt >= 0.0 and now - timing.hiddenAt <= reshowWithin);
        timing.restPos = mousePos;
        timing.restSince = now;
        timing.isShown = isWarm;
    } else if (not timing.isShown and Vector2Distance(mousePos, timing.restPos) > restRadius) {
        timing.restPos = mousePos;
        timing.restSince = now;
    }
    if (not timing.isShown and not isPressed and now - timing.restSince >= showDelay) { timing.isShown = true; }
    if (timing.isShown) {
        if (tooltip.league != LEAGUE_NONE) {
            drawAwardsTooltip(tooltip, mousePos);
        } else {
            drawTooltip(tooltip.text, mousePos);
        }
    }
    timing.request = std::move(tooltip);
}

inline constexpr auto AgreementsPad = 24.f;

// The agreements of the game: the name, the value, what it means
[[nodiscard]] auto makeAgreements(const GameLang lang = ctx().lang)
{
    const auto agreement = [lang](const GameText name, const GameText value, const GameText tooltip) {
        const auto text = [lang](const GameText t) { return std::string{localizeText(t, lang)}; };
        return std::tuple{text(name), text(value), text(tooltip)};
    };
    return std::array{
        agreement(GameText::Variant, GameText::Sochi, GameText::TooltipVariant),
        agreement(GameText::PoolLength, GameText::Ten, GameText::TooltipPoolLength),
        agreement(GameText::Assistance, GameText::Yes, GameText::TooltipAssistance),
        agreement(GameText::Stalingrad, GameText::Yes, GameText::TooltipStalingrad),
        agreement(GameText::TenGame, GameText::Checked, GameText::TooltipTenGame),
        agreement(GameText::Whist, GameText::ResponsibleGreedy, GameText::TooltipWhist),
        agreement(GameText::WhistOnEightNine, GameText::SecondResponsible, GameText::TooltipWhistOnEightNine),
        agreement(GameText::PassHalfWhistWhist, GameText::Yes, GameText::TooltipPassHalfWhistWhist),
        agreement(GameText::WhistPassHalfWhist, GameText::No, GameText::TooltipWhistPassHalfWhist),
        agreement(GameText::Consolation, GameText::Yes, GameText::TooltipConsolation),
        agreement(GameText::DownThree, GameText::Yes, GameText::TooltipDownThree),
        agreement(GameText::TalonBonus, GameText::No, GameText::TooltipTalonBonus),
        agreement(GameText::TalonOnPassing, GameText::Reveals, GameText::TooltipTalonOnPassing),
        agreement(GameText::SlidingPassing, GameText::Yes, GameText::TooltipSlidingPassing),
        agreement(GameText::PassingProgression, GameText::Arithmetic123, GameText::TooltipPassingProgression),
        agreement(GameText::EndThePassing, GameText::SevenPlayed, GameText::TooltipEndThePassing),
        agreement(GameText::GamesWithoutTalon, GameText::Yes, GameText::TooltipGamesWithoutTalon)};
}

// The widths of the labels of the names and of the values, in the GUI font that is set (the small one)
[[nodiscard]] auto agreementsColumnWidths(const auto& agreements) -> std::pair<float, float>
{
    auto nameTextWidth = 0.f;
    auto valueTextWidth = 0.f;
    for (const auto& [name, value, tooltipText] : agreements) {
        nameTextWidth = std::max(nameTextWidth, static_cast<float>(GetTextWidth(name.c_str())));
        valueTextWidth = std::max(valueTextWidth, static_cast<float>(GetTextWidth(value.c_str())));
    }
    const auto labelHorizontalPadding
        = 2.f * static_cast<float>(GuiGetStyle(LABEL, BORDER_WIDTH) + GuiGetStyle(LABEL, TEXT_PADDING)) + 2.f;
    const auto nameLabelWidth = nameTextWidth + labelHorizontalPadding;
    const auto valueLabelWidth = valueTextWidth + labelHorizontalPadding;
    return {nameLabelWidth, valueLabelWidth};
}

// How wide AGREEMENTS is, wherever it is asked: as in the language where it is the widest, so that it doesn't change
// with the language (the profile window is as wide)
[[nodiscard]] auto agreementsWidth() -> float
{
    return withGuiFont(ctx().fontS, [] {
        auto width = 0.f;
        for (const auto lang : {GameLang::English, GameLang::Ukrainian, GameLang::Russian}) {
            const auto [nameW, valueW] = agreementsColumnWidths(makeAgreements(lang));
            width = std::max(width, AgreementsPad * 3.f + nameW + valueW);
        }
        return width;
    });
}

auto drawAgreements(const float reservedTop) -> float
{
    if (not ctx().isLoggedIn or ctx().isGameStarted) { return 0.f; }
    // the same in every language; measured before, as it sets the default font back when done
    const auto groupBoxWidth = agreementsWidth();
    return withGuiFont(ctx().fontS, [&] {
        const auto agreementsGroupBoxText = ctx().localizeText(GameText::Agreements);
        const auto agreements = makeAgreements();
        static constexpr auto pad = AgreementsPad;
        const auto valueLabelWidth = agreementsColumnWidths(agreements).second;
        const auto nameLabelWidth = groupBoxWidth - pad * 3.f - valueLabelWidth; // the names take what is left
        static constexpr auto groupBoxHeight = pad * static_cast<float>(agreements.size() + 2);
        const auto anchor = r::Vector2{BorderMargin, reservedTop + (VirtualH - reservedTop - groupBoxHeight) * 0.5f};
        const auto valueColumnX = anchor.x + pad + nameLabelWidth + pad;
        const auto mousePos = r::Mouse::GetPosition();

        roundedWindowUi::drawGroup({anchor.x, anchor.y, groupBoxWidth, groupBoxHeight}, agreementsGroupBoxText);
        for (auto&& [i, agr] : agreements | rv::enumerate) {
            auto&& [name, value, tooltipText] = agr;
            const auto y = anchor.y + pad * static_cast<float>(i + 1);
            const auto rowRect = r::Rectangle{anchor.x + pad, y, groupBoxWidth - pad * 2.f, pad};
            const auto nameLabelRect = r::Rectangle{anchor.x + pad, y, nameLabelWidth, pad};
            const auto valueLabelRect = r::Rectangle{valueColumnX, y, valueLabelWidth, pad};
            const auto isRowHovered = sceneOwnsMouse() and mousePos.CheckCollision(rowRect);
            withGuiStyle(
                LABEL,
                TEXT_COLOR_NORMAL,
                ColorToInt(isRowHovered ? getGuiColor(LABEL, TEXT_COLOR_FOCUSED) : mutedTextColor(LABEL)),
                [&] { GuiLabel(nameLabelRect, name.data()); });
            withGuiStyle(
                LABEL,
                TEXT_COLOR_NORMAL,
                ColorToInt(isRowHovered ? getGuiColor(LABEL, TEXT_COLOR_FOCUSED) : mutedTextColor(LABEL)),
                [&] { GuiLabel(valueLabelRect, value.data()); });
            if (isRowHovered) { ctx().tooltip = tooltipText; }
        }
        return groupBoxHeight;
    });
}

// The eye beside a password, with its tooltip
auto drawPasswordToggle(const WindowId id, const r::Rectangle rec, bool& isShown) -> void
{
    ctx().keyInputs.keepKeyboardRects.push_back({id, rec});
    const auto isHovered = ownsMouse(id) and r::Mouse::GetPosition().CheckCollision(rec);
    if (isHovered and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) { toggleControl(isShown); }
    const auto state = isHovered ? (r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON) ? STATE_PRESSED : STATE_FOCUSED)
                                 : GuiState{STATE_NORMAL};
    if (isHovered) { ctx().tooltip = ctx().localizeText(isShown ? GameText::HidePassword : GameText::ShowPassword); }
    drawRoundedButtonSurface(rec, getGuiColor(BUTTON, BASE + state * 3), getGuiColor(BUTTON, BORDER + state * 3));
    const auto fSize = fontSize(ctx().fontEye);
    const auto icon = isShown ? EyeIcon : EyeSlashIcon;
    const auto bounds = ctx().fontEye.MeasureText(icon, fSize, FontSpacing);
    const auto pos = r::Vector2{rec.x + (rec.width - bounds.x) * 0.5f, rec.y + (rec.height - bounds.y) * 0.5f};
    ctx().fontEye.DrawText(icon, pos, fSize, FontSpacing, getGuiColor(BUTTON, TEXT + state * 3));
}

// Under the window of the login or of the sign-up: goes to the other one
inline constexpr auto LoginSwitchButtonGap = layout::Gap;
// as tall as the button of the window (Enter)
inline constexpr auto LoginSwitchButtonHeight = layout::ControlH;
// the window is moved up by half of what is under it, so that the two together are in the middle of the screen
inline constexpr auto LoginWindowShiftY = (LoginSwitchButtonGap + LoginSwitchButtonHeight) * 0.5f;

[[nodiscard]] constexpr auto loginSwitchButtonRect(const r::Rectangle& window) noexcept -> r::Rectangle
{ return {window.x, window.y + window.height + LoginSwitchButtonGap, window.width, LoginSwitchButtonHeight}; }

// The frames of the game, a second: as many as the display shows while a text field has the focus (`endKeyInputFrame`)
inline constexpr auto FramesPerSecond = 30;

auto pushKeyInput(KeyInput input) -> void
{
    auto& queue = ctx().keyInputs.queue;
    if (std::size(queue) < KeyInputs::MaxSize) {
        queue.push_back(std::move(input));
    } else {
        std::ranges::fill(input.text, '\0');
    }
}

// Use the browser's clipboard events: the system's shortcuts (Ctrl or Cmd+C/X/V, Shift+Insert) and its menus work
// on HTTP as well as HTTPS. Leave other elements alone, including the temporary textarea of `copyPlayerId`.
auto listenForClipboard() -> void
{
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM({
        const maxLength = $0;
        const forGame = (event) => !event.defaultPrevented && event.clipboardData &&
            (document.activeElement === document.body || document.activeElement === Module.canvas);
        const copy = (event) => {
            if (!forGame(event)) { return; }
            const text = Module.ccall('pref_selected_text', 'string', [], []);
            if (!text) { return; }
            event.clipboardData.setData('text/plain', text);
            event.preventDefault();
            if (event.type === 'cut') { Module.ccall('pref_on_cut', null, [], []); }
        };
        window.addEventListener('copy', copy);
        window.addEventListener('cut', copy);
        window.addEventListener('paste', (event) => {
            if (!forGame(event)) { return; }
            const text = event.clipboardData.getData('text/plain').slice(0, maxLength);
            if (text && Module.ccall('pref_on_paste', 'number', ['string'], [text])) { event.preventDefault(); }
        });
    }, KeyInputs::MaxSize);
#pragma GCC diagnostic pop
    // clang-format on
}

// What is pasted goes to the field that had the keys in the last frame, as if typed there, in one line: the line breaks
// and tabs are dropped and, but of a password, the spaces around it (an ID copied with them). The field takes what its
// rules allow (`editTextField`). False when no field has the keys: the paste is the browser's.
auto onPaste(const std::string_view pasted) -> bool
{
    const auto& inputs = ctx().keyInputs;
    const auto* const field = inputs.wasFocused;
    if (field == nullptr) { return false; }
    auto text = std::string{};
    for (const auto ch : pasted) {
        if (ch != '\r' and ch != '\n' and ch != '\t') { text += ch; }
    }
    if (not inputs.wasFocusedHidden) {
        const auto first = text.find_first_not_of(' ');
        text = first == std::string::npos ? std::string{} : text.substr(first, text.find_last_not_of(' ') - first + 1);
    }
    for (auto at = 0uz; at < std::size(text);) {
        auto size = 0;
        const auto codepoint = GetCodepointNext(std::data(text) + at, &size);
        at += static_cast<std::size_t>(std::max(size, 1));
        pushKeyInput(
            {.kind = KeyInput::Kind::Character, .codepoint = static_cast<char32_t>(codepoint), .target = field});
    }
    std::ranges::fill(text, '\0'); // a password isn't left in the memory
    return true;
}

// The keys that the text fields take, from the browser: every keydown, the repeats of a held key included, so that the
// system decides how soon and how fast a held key repeats, as in its own fields. GLFW (raylib) sees them as well, and
// keeps the browser from acting on a Backspace and a Tab.
auto onKeyDown(
    [[maybe_unused]] const int eventType,
    const EmscriptenKeyboardEvent* const event,
    [[maybe_unused]] void* const userData) -> bool
{
    using enum KeyInput::Kind;
    using Span = KeyInput::Span;
    const auto key = std::string_view{event->key};
    const auto hasField = ctx().keyInputs.wasFocused != nullptr;
    // Fall back to the physical key for Cyrillic, but not for another Latin letter (Q on AZERTY).
    const auto isA = key == "a" or key == "A" or (std::size(key) != 1 and std::string_view{event->code} == "KeyA");
    if (hasField and isA and (event->ctrlKey or event->metaKey) and not event->altKey and not event->shiftKey) {
        pushKeyInput({.kind = SelectAll});
        return EM_TRUE;
    }
    const auto kind = std::invoke([&] -> std::optional<KeyInput::Kind> {
        if (key == "Backspace") { return Backspace; }
        if (key == "Delete") { return Delete; }
        if (key == "ArrowLeft") { return Left; }
        if (key == "ArrowRight") { return Right; }
        if (key == "Home") { return Home; }
        if (key == "End") { return End; }
        if (key == "Tab") { return event->shiftKey ? ShiftTab : Tab; }
        if (key == "ArrowUp") { return Up; }
        if (key == "ArrowDown") { return Down; }
        if (key == "Enter") { return Enter; }
        return std::nullopt;
    });
    if (kind) {
        const auto span
            = event->metaKey ? Span::Line : (event->ctrlKey or event->altKey ? Span::Word : Span::Character);
        pushKeyInput({.kind = *kind, .span = span, .extend = event->shiftKey});
        if (hasField and not isFormKey(*kind)) { return EM_TRUE; }
    }
    return EM_FALSE;
}

// The characters typed, as the layout of the keyboard makes them (the keypress has them), in order with the keydowns.
// Not of a shortcut (Ctrl, Cmd), as GLFW takes them, but AltGr (Ctrl and Alt on Windows) types characters.
auto onKeyPress(
    [[maybe_unused]] const int eventType,
    const EmscriptenKeyboardEvent* const event,
    [[maybe_unused]] void* const userData) -> bool
{
    const auto isShortcut = (event->ctrlKey and not event->altKey) or event->metaKey;
    if (not isShortcut and event->charCode >= U' ' and event->charCode != 0x7F) {
        pushKeyInput({.kind = KeyInput::Kind::Character, .codepoint = event->charCode});
    }
    return EM_FALSE;
}

[[nodiscard]] constexpr auto isUtf8Continuation(const char c) noexcept -> bool
{ return (static_cast<unsigned char>(c) & 0xC0u) == 0x80u; }

[[nodiscard]] constexpr auto utf8Size(const char32_t codepoint) noexcept -> std::size_t
{
    if (codepoint < 0x80) { return 1; }
    if (codepoint < 0x800) { return 2; }
    return codepoint < 0x10000 ? 3 : 4;
}

[[nodiscard]] constexpr auto utf8SequenceSize(const char leadByte) noexcept -> std::size_t
{
    const auto lead = static_cast<unsigned char>(leadByte);
    if (lead >= 0xF0u) { return 4uz; }
    if (lead >= 0xE0u) { return 3uz; }
    if (lead >= 0xC0u) { return 2uz; }
    return 1uz;
}

[[nodiscard]] constexpr auto utf8OffsetToUtf16(const std::string_view text, std::size_t byteOffset) noexcept
    -> std::size_t
{
    byteOffset = std::min(byteOffset, std::size(text));
    auto utf16 = 0uz;
    for (auto i = 0uz; i < byteOffset;) {
        const auto size = utf8SequenceSize(text[i]);
        i = std::min(i + size, std::size(text));
        utf16 += size == 4uz ? 2uz : 1uz;
    }
    return utf16;
}

[[nodiscard]] constexpr auto utf16OffsetToUtf8(const std::string_view text, const std::size_t utf16Offset) noexcept
    -> std::size_t
{
    auto utf16 = 0uz;
    auto i = 0uz;
    while (i < std::size(text) and utf16 < utf16Offset) {
        const auto size = utf8SequenceSize(text[i]);
        const auto units = size == 4uz ? 2uz : 1uz;
        if (utf16 + units > utf16Offset) { break; }
        i = std::min(i + size, std::size(text));
        utf16 += units;
    }
    return i;
}

auto wipeKeyInput(KeyInput& input) noexcept -> void
{
    std::ranges::fill(input.text, '\0');
    input.text.clear();
}

auto clearKeyInputQueue(std::deque<KeyInput>& queue) noexcept -> void
{
    for (auto& input : queue) { wipeKeyInput(input); }
    queue.clear();
}

// where the character before `at` starts
[[nodiscard]] constexpr auto previousCharacter(const std::string_view text, std::size_t at) noexcept -> std::size_t
{
    at = std::min(at, std::size(text));
    while (at > 0 and isUtf8Continuation(text[--at])) { }
    return at;
}

// where the character after the one at `at` starts
[[nodiscard]] constexpr auto nextCharacter(const std::string_view text, std::size_t at) noexcept -> std::size_t
{
    if (at >= std::size(text)) { return std::size(text); }
    for (++at; at < std::size(text) and isUtf8Continuation(text[at]); ++at) { }
    return at;
}

// `text` cut to `maxSize` bytes at most, at the start of a character
[[nodiscard]] constexpr auto fitText(const std::string_view text, const std::size_t maxSize) noexcept
    -> std::string_view
{
    if (std::size(text) <= maxSize) { return text; }
    auto end = maxSize;
    while (end > 0 and isUtf8Continuation(text[end])) { --end; }
    return text.substr(0, end);
}

// What a word is made of, for Ctrl+Backspace and Ctrl+arrows: a run of characters of a word (letters, digits, `_`, all
// beyond ASCII), or of punctuation, with the spaces next to it
enum class TextClass : std::uint8_t {
    Space,
    Word,
    Punctuation,
};

[[nodiscard]] constexpr auto textClass(const char c) noexcept -> TextClass
{
    if (c == ' ') { return TextClass::Space; }
    const auto isBeyondAscii = static_cast<unsigned char>(c) >= 0x80u; // any byte of such a character
    const auto isWord = isBeyondAscii or isAsciiLetter(c) or isAsciiDigit(c) or c == '_';
    return isWord ? TextClass::Word : TextClass::Punctuation;
}

// the spaces before `at` and the word (or the punctuation) before them
[[nodiscard]] constexpr auto wordStart(const std::string_view text, std::size_t at) noexcept -> std::size_t
{
    while (at > 0 and text[at - 1] == ' ') { --at; }
    if (at == 0) { return 0; }
    const auto kind = textClass(text[at - 1]);
    while (at > 0 and textClass(text[at - 1]) == kind) { --at; }
    return at;
}

// the word (or the punctuation) after `at` and the spaces after it
[[nodiscard]] constexpr auto wordEnd(const std::string_view text, std::size_t at) noexcept -> std::size_t
{
    if (at < std::size(text) and text[at] != ' ') {
        const auto kind = textClass(text[at]);
        while (at < std::size(text) and textClass(text[at]) == kind) { ++at; }
    }
    while (at < std::size(text) and text[at] == ' ') { ++at; }
    return at;
}

// One key, returning whether the text changed. Ctrl (Alt on a Mac) goes by words, Cmd to the start or the end.
// A password has no words: a word of it is all of it before or after the cursor, as in the fields of the browsers.
auto applyTextKey(TextField& field, const KeyInput& input, const bool isPassword, const auto& isAllowed) -> bool
{
    using enum KeyInput::Kind;
    using Span = KeyInput::Span;
    auto& text = field.text;
    const auto [first, last] = std::minmax({field.anchor, field.cursor});
    const auto collapse = first != last and not input.extend and input.span == Span::Character;
    const auto back = [&](const Span span) {
        if (span == Span::Line or (span == Span::Word and isPassword)) { return 0uz; }
        return span == Span::Word ? wordStart(text, field.cursor) : previousCharacter(text, field.cursor);
    };
    const auto forward = [&](const Span span) {
        if (span == Span::Line or (span == Span::Word and isPassword)) { return std::size(text); }
        return span == Span::Word ? wordEnd(text, field.cursor) : nextCharacter(text, field.cursor);
    };
    switch (input.kind) {
    case Character: {
        // Check the two sides that would remain. A rejected character must not erase the selection.
        const auto view = std::string_view{text};
        if (not isAllowed(view.substr(0, first), view.substr(last), input.codepoint)) { return false; }
        auto size = 0;
        const auto* const encoded = CodepointToUTF8(static_cast<int>(input.codepoint), &size);
        text.replace(first, last - first, encoded, static_cast<std::size_t>(size));
        field.moveCursor(first + static_cast<std::size_t>(size));
        return true;
    }
    case Cut:
    case Backspace:
    case Delete: {
        const auto from = first == last and input.kind == Backspace ? back(input.span) : first;
        const auto to = first == last and input.kind == Delete ? forward(input.span) : last;
        if (from == to) { return false; }
        text.erase(from, to - from);
        field.moveCursor(from);
        return true;
    }
    case Left: field.moveCursor(collapse ? first : back(input.span), input.extend); break;
    case Right: field.moveCursor(collapse ? last : forward(input.span), input.extend); break;
    case Home: field.moveCursor(0, input.extend); break;
    case End: field.moveCursor(std::size(text), input.extend); break;
    case SelectAll:
        field.anchor = 0;
        field.cursor = std::size(text);
        break;
    case Replace: {
        const auto oldText = std::string_view{text};
        const auto rawText = std::string_view{input.text};
        const auto rawAnchor = utf16OffsetToUtf8(rawText, input.selStart);
        const auto rawCursor = utf16OffsetToUtf8(rawText, input.selEnd);
        if (rawText == oldText) {
            field.anchor = rawAnchor;
            field.cursor = rawCursor;
            return false;
        }
        const auto minSize = std::min(std::size(oldText), std::size(rawText));
        auto prefix = 0uz;
        while (prefix < minSize and oldText[prefix] == rawText[prefix]) { ++prefix; }
        while (
            prefix > 0
            and ((prefix < std::size(oldText) and isUtf8Continuation(oldText[prefix])) or (prefix < std::size(rawText) and isUtf8Continuation(rawText[prefix])))) {
            --prefix;
        }
        auto suffix = 0uz;
        const auto maxSuffix = minSize - prefix;
        while (suffix < maxSuffix
               and oldText[std::size(oldText) - 1 - suffix] == rawText[std::size(rawText) - 1 - suffix]) {
            ++suffix;
        }
        while (
            suffix > 0
            and (isUtf8Continuation(oldText[std::size(oldText) - suffix]) or isUtf8Continuation(rawText[std::size(rawText) - suffix]))) {
            --suffix;
        }
        const auto before = oldText.substr(0, prefix);
        const auto after = oldText.substr(std::size(oldText) - suffix);
        const auto insertedStart = prefix;
        const auto insertedEnd = std::size(rawText) - suffix;
        const auto inserted = rawText.substr(insertedStart, insertedEnd - insertedStart);
        auto built = std::string{before};
        auto mappedAnchor = rawAnchor <= insertedStart ? std::optional{rawAnchor} : std::nullopt;
        auto mappedCursor = rawCursor <= insertedStart ? std::optional{rawCursor} : std::nullopt;
        auto acceptedCount = 0uz;
        for (auto at = 0uz; at < std::size(inserted);) {
            const auto rawPos = insertedStart + at;
            if (not mappedAnchor and rawPos >= rawAnchor) { mappedAnchor = std::size(built); }
            if (not mappedCursor and rawPos >= rawCursor) { mappedCursor = std::size(built); }
            auto size = 0;
            const auto codepoint = static_cast<char32_t>(GetCodepointNext(std::data(inserted) + at, &size));
            at += static_cast<std::size_t>(std::max(size, 1));
            if (codepoint == U'\r' or codepoint == U'\n' or codepoint == U'\t') { continue; }
            if (not isAllowed(built, after, codepoint)) { continue; }
            auto encodedSize = 0;
            const auto* const encoded = CodepointToUTF8(static_cast<int>(codepoint), &encodedSize);
            built.append(encoded, static_cast<std::size_t>(encodedSize));
            ++acceptedCount;
        }
        if (not std::empty(inserted) and acceptedCount == 0 and prefix + suffix < std::size(oldText)) {
            if (isPassword) { std::ranges::fill(built, '\0'); }
            return false;
        }
        if (not mappedAnchor) {
            mappedAnchor = rawAnchor >= insertedEnd ? std::size(built) + (rawAnchor - insertedEnd) : std::size(built);
        }
        if (not mappedCursor) {
            mappedCursor = rawCursor >= insertedEnd ? std::size(built) + (rawCursor - insertedEnd) : std::size(built);
        }
        auto newText = built + std::string{after};
        if (isPassword) { std::ranges::fill(built, '\0'); }
        const auto changed = newText != text;
        if (isPassword) { std::ranges::fill(text, '\0'); }
        text = std::move(newText);
        field.anchor = *mappedAnchor;
        field.cursor = *mappedCursor;
        return changed;
    }
    case Tab:
    case ShiftTab:
    case Up:
    case Down:
    case Enter: break; // taken by the form
    }
    return false;
}

// The browser needs the selection during the copy or cut event, not at the next frame. Replay any earlier keys
// (even Ctrl+A may still be queued) on a copy, leaving the form to take the real edits in order. Never copy passwords
// or follow a focus change into another field.
[[nodiscard]] auto selectedText() -> std::string
{
    const auto& inputs = ctx().keyInputs;
    if (not inputs.wasFocused or not inputs.copyRule) { return {}; }
    auto field = *inputs.wasFocused;
    for (const auto& input : inputs.queue) {
        if (isFormKey(input.kind)) { return {}; }
        if (input.target and input.target != inputs.wasFocused) { continue; }
        applyTextKey(field, input, false, inputs.copyRule);
    }
    const auto [first, last] = std::minmax({field.anchor, field.cursor});
    return field.text.substr(first, last - first);
}

// What came of the keys in a text field (`editTextField`)
struct TextEdit {
    bool isChanged{}; // the text
    std::optional<KeyInput::Kind> formKey; // the key of the form (`isFormKey`) that has stopped it, for the form
};

// Each frame the focused field takes the keys in order, repeats included, up to the first key of its form
// (Tab, Shift+Tab, the arrows up and down, Enter). The keys after it are for the next frame, after the form has
// acted on it. A field that gets the focus has the cursor at its end (a click puts it where it is, `drawInputField`).
[[nodiscard]] auto editTextField(TextField& field, const bool isPassword, auto&& isAllowed) -> TextEdit
{
    auto& inputs = ctx().keyInputs;
    const auto now = ctx().window.GetTime();
    if (inputs.wasFocused != &field and inputs.focused != &field) {
        field.moveCursor(std::size(field.text));
        field.typedAt = now;
    }
    inputs.focused = &field;
    inputs.isFocusedHidden = isPassword;
    // At the start of a character (the text may have been changed by the form).
    field.cursor = std::size(fitText(field.text, field.cursor));
    field.anchor = std::size(fitText(field.text, field.anchor));
    auto edit = TextEdit{};
    while (not std::empty(inputs.queue)) {
        auto input = std::move(inputs.queue.front());
        inputs.queue.pop_front();
        if (input.target and input.target != &field) {
            wipeKeyInput(input);
            continue;
        }
        if (isFormKey(input.kind)) {
            inputs.isKept = true;
            edit.formKey = input.kind;
            break;
        }
        field.typedAt = now;
        if (applyTextKey(field, input, isPassword, isAllowed)) { edit.isChanged = true; }
        wipeKeyInput(input);
    }
    if (isPassword or edit.formKey) {
        inputs.copyRule = {};
    } else {
        inputs.copyRule = isAllowed;
    }
    std::ranges::fill(inputs.textAfterEdit, '\0');
    inputs.textAfterEdit = field.text;
    return edit;
}

// The first key of the form when none of its fields has the focus: what is typed before it goes nowhere, the keys after
// it are for the next frame
[[nodiscard]] auto takeFormKey() -> std::optional<KeyInput::Kind>
{
    auto& inputs = ctx().keyInputs;
    while (not std::empty(inputs.queue)) {
        auto input = std::move(inputs.queue.front());
        inputs.queue.pop_front();
        const auto kind = input.kind;
        wipeKeyInput(input);
        if (isFormKey(kind)) {
            inputs.isKept = true;
            return kind;
        }
    }
    return std::nullopt;
}

[[nodiscard]] auto cssToVirtualPos(const float cssX, const float cssY, const float canvasCssW, const float canvasCssH)
    -> std::optional<r::Vector2>
{
    if (canvasCssW <= 0.f
        or canvasCssH <= 0.f
        or ctx().scale <= 0.f
        or ctx().windowWidth <= 0
        or ctx().windowHeight <= 0) {
        return std::nullopt;
    }
    const auto fbX = cssX * (static_cast<float>(ctx().windowWidth) / canvasCssW);
    const auto fbY = cssY * (static_cast<float>(ctx().windowHeight) / canvasCssH);
    return r::Vector2{(fbX - ctx().offsetX) / ctx().scale, (fbY - ctx().offsetY) / ctx().scale};
}

[[nodiscard]] auto virtualRectToCss(const r::Rectangle& rect, const float canvasCssW, const float canvasCssH)
    -> r::Rectangle
{
    if (canvasCssW <= 0.f or canvasCssH <= 0.f or ctx().windowWidth <= 0 or ctx().windowHeight <= 0) { return {}; }
    const auto pxToCssX = canvasCssW / static_cast<float>(ctx().windowWidth);
    const auto pxToCssY = canvasCssH / static_cast<float>(ctx().windowHeight);
    return {
        (rect.x * ctx().scale + ctx().offsetX) * pxToCssX,
        (rect.y * ctx().scale + ctx().offsetY) * pxToCssY,
        rect.width * ctx().scale * pxToCssX,
        rect.height * ctx().scale * pxToCssY};
}

[[nodiscard]] constexpr auto textFieldKindName(const TextFieldKind kind) noexcept -> const char*
{
    switch (kind) {
    case TextFieldKind::Text: return "text";
    case TextFieldKind::Identifier: return "identifier";
    case TextFieldKind::Password: break;
    }
    return "password";
}

[[nodiscard]] constexpr auto enterKeyKindName(const EnterKeyKind kind) noexcept -> const char*
{
    switch (kind) {
    case EnterKeyKind::Done: return "done";
    case EnterKeyKind::Go: return "go";
    case EnterKeyKind::Next: return "next";
    case EnterKeyKind::Search: return "search";
    case EnterKeyKind::Send: break;
    }
    return "send";
}

auto callMobileInputField(
    const TextField& field,
    const TextFieldMeta& meta,
    const r::Rectangle& rect,
    const float canvasCssW,
    const float canvasCssH,
    const bool focus,
    const bool force) -> void
{
    const auto cssRect = virtualRectToCss(rect, canvasCssW, canvasCssH);
    const auto anchorUtf16 = static_cast<int>(utf8OffsetToUtf16(field.text, field.anchor));
    const auto cursorUtf16 = static_cast<int>(utf8OffsetToUtf16(field.text, field.cursor));
    const auto* const kind = textFieldKindName(meta.kind);
    const auto* const enterKey = enterKeyKindName(meta.enterKey);
    const auto maxLength = static_cast<int>(meta.maxLength);
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    if (focus) {
        EM_ASM(
            {
                window.prefMobileInput?.focusField(
                    UTF8ToString($0), $1, $2, UTF8ToString($3), UTF8ToString($4), $5, $6, $7, $8, $9);
            },
            field.text.c_str(),
            anchorUtf16,
            cursorUtf16,
            kind,
            enterKey,
            maxLength,
            cssRect.x,
            cssRect.y,
            cssRect.width,
            cssRect.height);
    } else {
        EM_ASM(
            {
                window.prefMobileInput?.syncField(
                    UTF8ToString($0), $1, $2, UTF8ToString($3), UTF8ToString($4), $5, $6, $7, $8, $9, $10 !== 0);
            },
            field.text.c_str(),
            anchorUtf16,
            cursorUtf16,
            kind,
            enterKey,
            maxLength,
            cssRect.x,
            cssRect.y,
            cssRect.width,
            cssRect.height,
            force ? 1 : 0);
    }
#pragma GCC diagnostic pop
    // clang-format on
}

[[nodiscard]] auto windowUnderMouse(const r::Vector2& mouse) -> std::optional<WindowId>;

[[nodiscard]] auto onTouchTextField(const float cssX, const float cssY, const float canvasCssW, const float canvasCssH)
    -> int
{
    const auto virtualPos = cssToVirtualPos(cssX, cssY, canvasCssW, canvasCssH);
    if (not virtualPos) { return 0; }
    const auto topWindow = windowUnderMouse(*virtualPos);
    if (not topWindow) { return 0; }
    auto& inputs = ctx().keyInputs;
    for (const auto& entry : inputs.drawnFields) {
        if (entry.meta.window == *topWindow and entry.meta.isEditable and virtualPos->CheckCollision(entry.rect)) {
            raiseWindow(*topWindow);
            inputs.pendingTouch = {entry.field, *virtualPos};
            callMobileInputField(*entry.field, entry.meta, entry.rect, canvasCssW, canvasCssH, true, false);
            return 1;
        }
    }
    for (const auto& entry : inputs.keepKeyboardRects) {
        if (entry.window == *topWindow and virtualPos->CheckCollision(entry.rect)) { return 2; }
    }
    return 0;
}

auto onMobileTextInput(
    const std::string_view text, const int anchorUtf16, const int cursorUtf16, const bool isComposing) -> void
{
    auto& inputs = ctx().keyInputs;
    const auto* const target = inputs.pendingTouch.field ? inputs.pendingTouch.field : inputs.wasFocused;
    if (target == nullptr) { return; }
    const auto anchor = static_cast<std::size_t>(std::max(anchorUtf16, 0));
    const auto cursor = static_cast<std::size_t>(std::max(cursorUtf16, 0));
    if (not std::empty(inputs.queue)
        and inputs.queue.back().kind == KeyInput::Kind::Replace
        and inputs.queue.back().target == target) {
        auto& back = inputs.queue.back();
        std::ranges::fill(back.text, '\0');
        back.text.assign(text);
        back.selStart = anchor;
        back.selEnd = cursor;
        back.isComposing = isComposing;
        return;
    }
    pushKeyInput({
        .kind = KeyInput::Kind::Replace,
        .target = target,
        .text = std::string{text},
        .selStart = anchor,
        .selEnd = cursor,
        .isComposing = isComposing,
    });
}

auto onMobileFormKey(const int kindCode) -> void
{
    using enum KeyInput::Kind;
    const auto kind = std::invoke([&] -> std::optional<KeyInput::Kind> {
        switch (kindCode) {
        case 0: return Tab;
        case 1: return ShiftTab;
        case 2: return Up;
        case 3: return Down;
        case 4: return Enter;
        default: return std::nullopt;
        }
    });
    if (kind) { pushKeyInput({.kind = *kind}); }
}

// At the end of a frame: the keys that no field has taken are gone. While a field has the focus, the frames follow the
// display (requestAnimationFrame) rather than the 30 a second of the game, so that what is typed is seen at once.
auto endKeyInputFrame() -> void
{
    auto& inputs = ctx().keyInputs;
    const auto touchedField = std::exchange(inputs.pendingTouch, {}).field;
    if (not std::exchange(inputs.isKept, false)) { clearKeyInputQueue(inputs.queue); }
    const auto wasFocused = inputs.wasFocused != nullptr;
    inputs.wasFocused = std::exchange(inputs.focused, nullptr);
    inputs.wasFocusedHidden = std::exchange(inputs.isFocusedHidden, false);
    if (const auto isFocused = inputs.wasFocused != nullptr; isFocused != wasFocused) {
        if (isFocused) {
            emscripten_set_main_loop_timing(EM_TIMING_RAF, 1);
        } else {
            emscripten_set_main_loop_timing(EM_TIMING_SETTIMEOUT, 1000 / FramesPerSecond);
        }
    }
    if (inputs.isMobileInputActive) {
        const auto it = std::ranges::find_if(inputs.drawnFields, [&](const KeyInputs::DrawnField& entry) {
            return entry.field == inputs.wasFocused and entry.meta.isEditable;
        });
        auto canvasCssW = 0.0;
        auto canvasCssH = 0.0;
        if (it == std::end(inputs.drawnFields)
            or emscripten_get_element_css_size("#canvas", &canvasCssW, &canvasCssH) != EMSCRIPTEN_RESULT_SUCCESS) {
            inputs.lastSyncedField = nullptr;
            inputs.isMobileInputActive = false;
            EM_ASM({
                if (window.prefMobileInput) { window.prefMobileInput.deactivate(); }
            });
        } else {
            const auto force = inputs.lastSyncedField != inputs.wasFocused
                or touchedField == inputs.wasFocused
                or it->field->text != inputs.textAfterEdit;
            callMobileInputField(
                *it->field,
                it->meta,
                it->rect,
                static_cast<float>(canvasCssW),
                static_cast<float>(canvasCssH),
                false,
                force);
            inputs.lastSyncedField = inputs.wasFocused;
        }
    } else {
        inputs.lastSyncedField = nullptr;
    }
    std::ranges::fill(inputs.textAfterEdit, '\0');
    inputs.textAfterEdit.clear();
}

// The rules of the fields, given the text before and after the selection. Passwords and friend searches take
// printable ASCII, `maxSize` characters at most.
[[nodiscard]] auto asciiCharacters(const std::size_t maxSize)
{
    return [maxSize](const std::string_view before, const std::string_view after, const char32_t ch) {
        return ch < 0x80 and isPrintableAscii(static_cast<char>(ch)) and std::size(before) + std::size(after) < maxSize;
    };
}

// A message or a login name (users made with pref-cli aren't held to the sign-up rules): any printable character
// that fits in `maxSize` bytes of UTF-8.
[[nodiscard]] auto textCharacters(const std::size_t maxSize)
{
    return [maxSize](const std::string_view before, const std::string_view after, const char32_t ch) {
        return ch >= U' ' and ch != 0x7F and std::size(before) + std::size(after) + utf8Size(ch) <= maxSize;
    };
}

// The name at the sign-up: a letter first, a letter or a digit after it, a separator between two of them (or at the
// end, being typed), as long as a name can be (`isValidPlayerName`)
[[nodiscard]] auto isSignUpNameCharacter(const std::string_view before, const std::string_view after, const char32_t ch)
    -> bool
{
    if (ch >= 0x80 or std::size(before) + std::size(after) >= MaxPlayerNameLength) { return false; }
    const auto c = static_cast<char>(ch);
    if (std::empty(before)) { return isAsciiLetter(c); }
    if (isAsciiLetter(c) or isAsciiDigit(c)) { return true; }
    return isNameSeparator(c)
        and not isNameSeparator(before.back())
        and (std::empty(after) or not isNameSeparator(after.front()));
}

// name, password, the hint and the button (Enter); under the password as much room as under the fields of the sign-up
inline constexpr auto LoginWindowHeight = roundedWindowUi::HeaderH
    + layout::Pad * 3.f
    + layout::ControlH * 2.f
    + layout::Gap
    + layout::HintH
    + layout::ControlH;
inline constexpr auto LoginWindowWidth = layout::DialogW;

// A run of a line of text in one color
struct ColoredRun {
    std::string text;
    r::Color color;
};
using ColoredLine = std::vector<ColoredRun>;

auto appendColoredRun(ColoredLine& line, const std::string_view text, const r::Color color) -> void
{
    if (text.empty()) { return; }
    if (not line.empty() and line.back().color == color) {
        line.back().text += text;
    } else {
        line.push_back({std::string{text}, color});
    }
}

[[nodiscard]] auto coloredLineWidth(const r::Font& font, const float fontSize, const ColoredLine& line) -> float
{
    auto width = 0.f;
    for (const auto& run : line) { width += font.MeasureText(run.text, fontSize, FontSpacing).x; }
    // The spacing between the runs is the same as between the letters of one text.
    return line.empty() ? 0.f : width + FontSpacing * static_cast<float>(line.size() - 1);
}

// Wrap at spaces when possible, but split a long word (e.g. a name) at UTF-8 character boundaries when needed.
// Measure the whole line regardless of color; its pieces take their colors from the original runs.
[[nodiscard]] auto wrapColoredText(
    const r::Font& font, const float fontSize, const ColoredLine& runs, const float width) -> std::vector<ColoredLine>
{
    auto text = std::string{};
    for (const auto& run : runs) { text += run.text; }
    const auto measure = [&](const std::size_t first, const std::size_t last) {
        return font.MeasureText(text.substr(first, last - first), fontSize, FontSpacing).x;
    };
    auto lines = std::vector<ColoredLine>{};
    for (auto first = text.find_first_not_of(' '); first != std::string::npos;
         first = text.find_first_not_of(' ', first)) {
        auto last = first;
        auto space = std::string::npos;
        const auto paragraphEnd = text.find('\n', first);
        const auto limit = paragraphEnd == std::string::npos ? text.size() : paragraphEnd;
        if (measure(first, limit) <= width) {
            last = limit;
        } else {
            while (last < limit) {
                if (text[last] == ' ' and last > first and text[last - 1] != ' ') { space = last; }
                const auto next = nextCharacter(text, last);
                if (last > first and measure(first, next) > width) {
                    if (space != std::string::npos) { last = space; }
                    break;
                }
                last = next;
            }
        }
        const auto nextLine = last == paragraphEnd ? last + 1 : last;
        while (last > first and text[last - 1] == ' ') { --last; }
        auto& line = lines.emplace_back();
        auto runStart = 0uz;
        for (const auto& run : runs) {
            const auto runEnd = runStart + run.text.size();
            const auto from = std::max(first, runStart);
            const auto to = std::min(last, runEnd);
            if (from < to) {
                appendColoredRun(line, std::string_view{run.text}.substr(from - runStart, to - from), run.color);
            }
            if (runEnd >= last) { break; }
            runStart = runEnd;
        }
        first = nextLine;
    }
    return lines;
}

// `format` with `name` for its "{}", in `color` but for the name, which is in `nameColor`, wherever the lines break.
// Then the runs of `tail`, if any, in their colors, never broken.
[[nodiscard]] auto wrapWithName(
    const r::Font& font,
    const float fontSize,
    const std::string_view format,
    const std::string_view name,
    const r::Color color,
    const r::Color nameColor,
    const float width,
    const ColoredLine& tail = {}) -> std::vector<ColoredLine>
{
    const auto namePos = format.find("{}");
    auto runs = ColoredLine{};
    if (namePos == std::string_view::npos) {
        runs.push_back({std::string{format}, color});
    } else {
        runs.push_back({std::string{format.substr(0, namePos)}, color});
        runs.push_back({std::string{name}, nameColor});
        runs.push_back({std::string{format.substr(namePos + 2)}, color});
    }
    auto lines = wrapColoredText(font, fontSize, runs, width);
    if (not tail.empty()) {
        if (not lines.empty() and not lines.back().empty()) {
            auto candidate = lines.back();
            appendColoredRun(candidate, " ", color);
            for (const auto& run : tail) { appendColoredRun(candidate, run.text, run.color); }
            if (coloredLineWidth(font, fontSize, candidate) <= width) {
                lines.back() = std::move(candidate);
                return lines;
            }
        }
        lines.push_back(tail);
    }
    return lines;
}

// The lines of `part` centered in `box`, from `y` on, each run in its color; returns where they end
auto drawCenteredLines(
    const r::Font& font,
    const float fontSize,
    const std::vector<ColoredLine>& part,
    const r::Rectangle& box,
    float y,
    const float lineH,
    const float alpha = 1.f) -> float
{
    for (const auto& line : part) {
        const auto lineW = coloredLineWidth(font, fontSize, line);
        auto x = box.x + (box.width - lineW) * 0.5f;
        for (const auto& [text, runColor] : line) {
            font.DrawText(
                text, {x, y}, fontSize, FontSpacing, alpha == 1.f ? runColor : r::Color{Fade(runColor, alpha)});
            x += font.MeasureText(text, fontSize, FontSpacing).x + FontSpacing;
        }
        y += lineH;
    }
    return y;
}

// What is under the fields of a login or a sign-up: an error (why it didn't work out, what is wrong with what is
// typed) or, when there is none, what the player does next
struct LoginHint {
    GameText text = GameText::None;
    bool isError{};
};

// Under it, dimmer, the way to the other window (`other`), unless it is `None`. Echo a short detail here too;
// longer messages belong in the popup, not across the controls of the login form.
auto drawLoginHint(
    const r::Rectangle& area,
    const LoginHint hint,
    const GameText other = GameText::None,
    const std::string& detail = {}) -> void
{
    static constexpr auto lineGap = layout::LineGap;
    const auto& font = ctx().fontS;
    const auto fontSize = ctx().fontSizeS();
    const auto lineH = font.MeasureText("Ag", fontSize, FontSpacing).y;
    const auto step = lineH + lineGap;
    const auto canWrap = area.height >= lineH * 2.f + lineGap;
    const auto hintColor = hint.isError ? redColor() : getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    const auto hintLines = std::invoke([&] -> std::vector<ColoredLine> {
        if (hint.text == GameText::None) { return {}; }
        auto text = ctx().localizeText(hint.text);
        if (canWrap) { return wrapColoredText(font, fontSize, {{std::move(text), hintColor}}, area.width); }
        return {{{std::move(text), hintColor}}};
    });
    const auto hasDetail = std::size(hintLines) == 1
        and not detail.empty()
        and detail.find_first_of("\r\n") == std::string::npos
        and font.MeasureText(detail, fontSize, FontSpacing).x <= area.width;
    // a detail takes the place of the other line: the area has two
    const auto hasOther = other != GameText::None and not hasDetail and std::size(hintLines) <= 1;
    const auto lines = static_cast<float>(std::size(hintLines) + (hasOther ? 1uz : 0uz) + (hasDetail ? 1uz : 0uz));
    auto y = area.y + (area.height - lineH * lines - lineGap * std::max(lines - 1.f, 0.f)) * 0.5f;
    if (not hintLines.empty()) {
        y = drawCenteredLines(font, fontSize, hintLines, area, y, step);
        if (hasDetail) {
            const auto width = font.MeasureText(detail, fontSize, FontSpacing).x;
            font.DrawText(detail, {area.x + (area.width - width) * 0.5f, y}, fontSize, FontSpacing, hintColor);
        }
    }
    if (hasOther) {
        const auto text = ctx().localizeText(other);
        const auto width = font.MeasureText(text, fontSize, FontSpacing).x;
        font.DrawText(text, {area.x + (area.width - width) * 0.5f, y}, fontSize, FontSpacing, mutedTextColor(TEXTBOX));
    }
}

// A text field (`TextField`, typed in with `editTextField` while it is active): a password is shown as stars unless the
// player asks to see it, an empty field tells what it is for. A text wider than the field is scrolled to keep the
// cursor in sight. The active field highlights the part of its selection in sight. A click places the cursor and
// clears the selection, or extends it from its anchor with Shift. The cursor blinks, but not while the player types.
auto drawInputField(
    const r::Rectangle& rect,
    TextField& field,
    const bool isHidden,
    const bool isActive,
    const GameText placeholder,
    const TextFieldMeta& meta) -> void
{
    ctx().keyInputs.drawnFields.push_back({meta, rect, &field});
    static constexpr auto pad = layout::Pad;
    static constexpr auto cursorW = 4.f;
    const auto& font = ctx().fontS;
    const auto fontSize = ctx().fontSizeS();
    const auto textPad = getStyle(TEXTBOX, TEXT_PADDING) + getStyle(TEXTBOX, BORDER_WIDTH);
    const auto mousePos = r::Mouse::GetPosition();
    const auto isHovered = guiOwnsMouse and mousePos.CheckCollision(rect);
    const auto state = isActive ? STATE_PRESSED : (isHovered ? STATE_FOCUSED : STATE_NORMAL);
    constexpr auto radius = 10.f;
    const Color fill = isActive ? getGuiColor(TEXTBOX, BASE_COLOR_PRESSED) : r::Color{BLANK};
    const auto under = ColorAlphaBlend(getGuiColor(BACKGROUND_COLOR), fill, WHITE);
    const auto ink = fieldTextColor(getGuiColor(TEXTBOX, TEXT + state * 3), under);
    roundedWindowUi::surface(
        rect, radius, fill, getGuiColor(TEXTBOX, BORDER + state * 3), getStyle(TEXTBOX, BORDER_WIDTH));
    const auto& text = field.text;
    // where every character starts in the text, and its end
    auto starts = std::vector<std::size_t>{};
    for (auto i = 0uz; i < std::size(text); i = nextCharacter(text, i)) { starts.push_back(i); }
    const auto count = std::size(starts);
    starts.push_back(std::size(text));
    // what is drawn: a star for every character of a hidden one
    const auto shown = isHidden ? std::string(count, '*') : text;
    const auto offset = [&](const std::size_t k) { return isHidden ? k : starts[k]; };
    // the widths of the characters before every one, as raylib measures a text: their advances, and the spacing
    // between them
    auto widthsBefore = std::vector<float>(count + 1, 0.f);
    for (auto k = 0uz; k < count; ++k) {
        const auto character = shown.substr(offset(k), offset(k + 1) - offset(k));
        widthsBefore[k + 1] = widthsBefore[k] + font.MeasureText(character, fontSize, FontSpacing).x;
    }
    const auto widthOf = [&](const std::size_t from, const std::size_t to) {
        return to <= from ? 0.f
                          : widthsBefore[to] - widthsBefore[from] + FontSpacing * static_cast<float>(to - from - 1);
    };
    const auto characterAt = [&](const std::size_t byte) {
        return static_cast<std::size_t>(std::ranges::distance(
            std::begin(starts), std::ranges::lower_bound(starts, std::min(byte, std::size(text)))));
    };
    auto cursor = characterAt(field.cursor);
    // of a text wider than the field, what is around the cursor: the field is filled up to its end
    const auto room = rect.width - textPad * 2.f - cursorW;
    auto& first = field.scroll;
    first = std::min(first, cursor);
    while (first < cursor and widthOf(first, cursor) > room) { ++first; }
    while (first > 0 and widthOf(first - 1, count) <= room) { --first; }
    auto last = first;
    while (last < count and widthOf(first, last + 1) <= room) { ++last; }
    const auto textHeight = font.MeasureText("Ag", fontSize, FontSpacing).y;
    const auto pos = r::Vector2{rect.x + textPad, rect.y + (rect.height - textHeight) * 0.5f};
    const auto now = ctx().window.GetTime();
    const auto isTouchClick = ctx().keyInputs.pendingTouch.field == &field;
    if (isActive and ((isHovered and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) or isTouchClick)) {
        const auto clickX = isTouchClick ? ctx().keyInputs.pendingTouch.virtualPos.x : mousePos.x;
        // between the two characters nearest to the click
        cursor = first;
        while (cursor < last and pos.x + widthOf(first, cursor + 1) - widthOf(cursor, cursor + 1) * 0.5f < clickX) {
            ++cursor;
        }
        const auto extend
            = not isTouchClick and (r::Keyboard::IsKeyDown(KEY_LEFT_SHIFT) or r::Keyboard::IsKeyDown(KEY_RIGHT_SHIFT));
        field.moveCursor(starts[cursor], extend);
        field.typedAt = now;
    }
    const auto markY = rect.y + pad * 0.5f;
    const auto markH = rect.height - pad;
    if (std::empty(text)) {
        // Fit even the longer hints (the search for a phrase) beside the cursor.
        roundedWindowUi::label(
            {pos.x + cursorW, rect.y, room, rect.height}, ctx().localizeText(placeholder), fieldHintColor(ink, under));
    } else {
        const auto drawRun = [&](const std::size_t from, const std::size_t to, const Color color) {
            if (from == to) { return; }
            const auto x = pos.x + widthOf(first, from) + (from > first ? FontSpacing : 0.f);
            const auto part = shown.substr(offset(from), offset(to) - offset(from));
            font.DrawText(part, {x, pos.y}, fontSize, FontSpacing, color);
        };
        const auto anchor = isActive ? characterAt(field.anchor) : cursor;
        const auto [low, high] = std::minmax(anchor, cursor);
        const auto selectedFirst = std::clamp(low, first, last);
        const auto selectedLast = std::clamp(high, first, last);
        if (selectedFirst < selectedLast) {
            // Inside the visible run, split the spacing at each edge of the selection.
            const auto left
                = pos.x + widthOf(first, selectedFirst) + (selectedFirst > first ? FontSpacing * 0.5f : 0.f);
            const auto right = pos.x + widthOf(first, selectedLast) + (selectedLast < last ? FontSpacing * 0.5f : 0.f);
            auto selectionFill = contrastingInk(getGuiColor(TEXTBOX, BORDER_COLOR_PRESSED), under, 3.f);
            selectionFill.a = 255;
            r::Rectangle{left, markY, right - left, markH}.Draw(selectionFill);
            drawRun(first, selectedFirst, ink);
            drawRun(selectedFirst, selectedLast, fieldTextColor(ink, selectionFill));
            drawRun(selectedLast, last, ink);
        } else {
            drawRun(first, last, ink);
        }
    }
    if (isActive and static_cast<int>((now - field.typedAt) * 2.) % 2 == 0) {
        // after the last character, or in the middle of the space between two
        const auto cursorX = pos.x
            + widthOf(first, cursor)
            + (cursor == last ? (cursor > first ? 2.f : 0.f) : (FontSpacing - cursorW) * 0.5f);
        r::Rectangle{cursorX, markY, cursorW, markH}.Draw(getGuiColor(TEXTBOX, BORDER_COLOR_PRESSED));
    }
}

// The server usually answers a login or a sign-up at once: only a longer wait is shown (the hint, the button disabled,
// the way to the other window gone), so that a quick answer, a wrong password included, doesn't flicker
[[nodiscard]] auto isWaitShown(const bool isPending) -> bool
{
    static constexpr auto showAfterSec = 0.5;
    return isPending and ctx().window.GetTime() - ctx().pendingSince >= showAfterSec;
}

auto drawLoginScreen() -> void
{
    static auto isBackFromSignUp = false;
    if (ctx().signUp.isVisible) { isBackFromSignUp = true; }
    static auto passwordField = TextField{};
    // the browser is asked for a remembered password once every time the window is shown after a login
    static auto isCredentialRequested = false;
    // the password is kept after a failed login (typed again only after a logout)
    if (ctx().isLoggedIn) {
        passwordField.wipe();
        isCredentialRequested = false;
        ctx().rememberedCredential.reset();
    }
    if (ctx().isLoggedIn or ctx().isLoginInProgress or ctx().signUp.isVisible or ctx().loginTerms.isVisible) { return; }
    if (not std::exchange(isCredentialRequested, true)) { requestPasswordCredential(); }

    enum class LoginInputField {
        login,
        password,
    };

    static constexpr auto pad = layout::Pad;
    static constexpr auto fieldH = layout::ControlH;
    static constexpr auto buttonH = layout::ControlH;
    static constexpr auto headerH = roundedWindowUi::HeaderH;
    static constexpr auto eyeGap = layout::IconGap;
    static const auto textInputBox = r::Rectangle{
        (VirtualW - LoginWindowWidth) * 0.5f,
        (VirtualH - LoginWindowHeight) * 0.5f - LoginWindowShiftY,
        LoginWindowWidth,
        LoginWindowHeight};
    static const auto loginInputBox
        = r::Rectangle{textInputBox.x + pad, textInputBox.y + headerH + pad, textInputBox.width - pad * 2.f, fieldH};
    static const auto passwordInputBox = r::Rectangle{
        loginInputBox.x, loginInputBox.y + fieldH + layout::Gap, loginInputBox.width - eyeGap - fieldH, fieldH};
    static const auto eye
        = r::Rectangle{passwordInputBox.x + passwordInputBox.width + eyeGap, passwordInputBox.y, fieldH, fieldH};
    static const auto hintArea = r::Rectangle{
        textInputBox.x + pad * 0.5f, passwordInputBox.y + fieldH, textInputBox.width - pad, layout::HintH + pad};
    static const auto enterButton = r::Rectangle{
        textInputBox.x + pad,
        textInputBox.y + textInputBox.height - buttonH - pad,
        textInputBox.width - pad * 2.f,
        buttonH};
    const auto switchButton = loginSwitchButtonRect(textInputBox);

    static bool passwordViewActive = false;
    // the name is typed first, as when the game is opened: the click that led to the sign-up took it out of the field
    static auto activeField = LoginInputField::login;
    static auto isEditing = true; // the active field has the focus: a click elsewhere takes it away
    if (std::exchange(isBackFromSignUp, false)) {
        isEditing = true;
        activeField = LoginInputField::login;
    }
    static auto loginField = std::invoke([] {
        auto field = TextField{};
        field.set(ctx().myPlayerName);
        return field;
    });
    // the field has the name the player has now: a new one after a rename (or after a login with the token)
    static auto shownName = ctx().myPlayerName;
    if (shownName != ctx().myPlayerName) {
        shownName = ctx().myPlayerName;
        loginField.set(shownName);
    }
    // what the browser has remembered goes into the fields, unless the player has begun to type the password
    if (auto credential = std::exchange(ctx().rememberedCredential, std::nullopt);
        credential and not ctx().isLoginPending and std::empty(passwordField.text)) {
        loginField.set(fitText(credential->first, MaxPlayerNameLength));
        passwordField.set(fitText(credential->second, MaxPasswordLength));
        std::ranges::fill(credential->second, '\0');
        // what is left is to press Enter
        isEditing = false;
        activeField = LoginInputField::password;
    }
    static auto typed = std::optional<std::string>{};
    const auto typedNow = [&] { return fmt::format("{}\n{}", loginField.text, passwordField.text); };
    // the password stays in its field after the server answers (an error, a wrong name or password): it isn't typed
    // again. What is typed then is not a change of the player: the answer stays told.
    static auto wasLoginPending = false;
    if (std::exchange(wasLoginPending, ctx().isLoginPending) and not ctx().isLoginPending) { typed = typedNow(); }
    // the keys are of the window on top that takes them (see `hasKeyboard`), the mouse of the one under it
    const auto isKeyboard = hasKeyboard(WindowId::Login);
    const auto isPressed = ownsMouse(WindowId::Login) and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON);
    // the field clicked is the one typed in, and the one Tab leaves; the eye leaves the field as it is
    const auto mousePos = r::Mouse::GetPosition();
    if (isPressed and not mousePos.CheckCollision(eye)) {
        isEditing = true;
        if (mousePos.CheckCollision(loginInputBox)) {
            activeField = LoginInputField::login;
        } else if (mousePos.CheckCollision(passwordInputBox)) {
            activeField = LoginInputField::password;
        } else {
            isEditing = false;
        }
    }
    if (ctx().keyInputs.pendingTouch.field == &loginField) {
        activeField = LoginInputField::login;
        isEditing = true;
    } else if (ctx().keyInputs.pendingTouch.field == &passwordField) {
        activeField = LoginInputField::password;
        isEditing = true;
    }
    // what is sent stays as it is until the answer
    const auto formKey = std::invoke([&] -> std::optional<KeyInput::Kind> {
        if (not isKeyboard) { return std::nullopt; }
        if (not isEditing or ctx().isLoginPending) { return takeFormKey(); }
        if (activeField == LoginInputField::login) {
            return editTextField(loginField, false, textCharacters(MaxPlayerNameLength)).formKey;
        }
        return editTextField(passwordField, true, asciiCharacters(MaxPasswordLength)).formKey;
    });
    // of the two fields, the other one
    if (formKey == KeyInput::Kind::Tab or formKey == KeyInput::Kind::ShiftTab) {
        activeField = activeField == LoginInputField::login ? LoginInputField::password : LoginInputField::login;
        isEditing = true;
    } else if (
        formKey == KeyInput::Kind::Enter
        and activeField == LoginInputField::login
        and not std::empty(loginField.text)
        and std::empty(passwordField.text)) {
        activeField = LoginInputField::password;
        isEditing = true;
    }

    roundedWindowUi::drawChrome(
        WindowId::Login, textInputBox, GameText::Login, LoginIcon, roundedWindowUi::CloseButton::Hidden);
    addWindowRect(WindowId::Login, textInputBox);
    addWindowRect(WindowId::Login, switchButton);
    const auto hasName = not std::empty(loginField.text);
    const auto hasPassword = not std::empty(passwordField.text);
    // the password is typed as in the sign-up: stars unless the eye is pressed
    const auto isActive = [&](const LoginInputField field) {
        return isKeyboard and not ctx().isLoginPending and isEditing and activeField == field;
    };
    drawInputField(
        loginInputBox,
        loginField,
        false,
        isActive(LoginInputField::login),
        GameText::PlayerName,
        {.window = WindowId::Login,
         .kind = TextFieldKind::Identifier,
         .enterKey = hasPassword ? EnterKeyKind::Go : EnterKeyKind::Next,
         .maxLength = MaxPlayerNameLength,
         .isEditable = not ctx().isLoginPending});
    drawInputField(
        passwordInputBox,
        passwordField,
        not passwordViewActive,
        isActive(LoginInputField::password),
        GameText::Password,
        {.window = WindowId::Login,
         .kind = TextFieldKind::Password,
         .enterKey = EnterKeyKind::Go,
         .maxLength = MaxPasswordLength,
         .isEditable = not ctx().isLoginPending});
    drawPasswordToggle(WindowId::Login, eye, passwordViewActive);

    // what the server didn't accept is told until the player changes what they have typed
    if (auto nowTyped = typedNow(); nowTyped != typed) {
        if (typed and not ctx().isLoginPending) {
            ctx().loginError = GameText::None;
            ctx().loginNotice = GameText::None;
        }
        typed = std::move(nowTyped);
    }
    drawLoginHint(
        hintArea,
        std::invoke([&] {
            if (isWaitShown(ctx().isLoginPending)) { return LoginHint{GameText::LoggingIn}; }
            if (ctx().loginError != GameText::None) { return LoginHint{ctx().loginError, true}; }
            if (ctx().loginNotice != GameText::None) { return LoginHint{ctx().loginNotice}; }
            // what is still missing
            if (not hasName and not hasPassword) { return LoginHint{GameText::EnterNameAndPassword}; }
            if (not hasName) { return LoginHint{GameText::EnterName}; }
            if (not hasPassword) { return LoginHint{GameText::EnterPassword}; }
            return LoginHint{GameText::PressEnterToLogIn};
        }),
        isWaitShown(ctx().isLoginPending) ? GameText::None : GameText::NoAccountSignUp,
        isWaitShown(ctx().isLoginPending) or ctx().loginError == GameText::None ? std::string{}
                                                                                : ctx().loginErrorDetail);

    const auto canLogIn = not ctx().isLoginPending and hasName and hasPassword;
    const auto isEnterClicked = withGuiFont(ctx().fontS, [&] {
        const auto enterText = ctx().localizeText(GameText::Enter);
        const auto isDisabled = not canLogIn and (not ctx().isLoginPending or isWaitShown(true));
        return withGuiState(
            STATE_DISABLED, isDisabled, [&] { return drawRoundedButtonInput(enterButton, enterText.c_str()); });
    });
    if (withGuiFont(ctx().fontS, [&] {
            const auto signUpText = ctx().localizeText(GameText::SignUpButton);
            return drawRoundedButton(switchButton, signUpText.c_str(), UiSound::Open);
        })) {
        ctx().loginError = GameText::None;
        ctx().loginNotice = GameText::None;
        ctx().signUp.show();
        return;
    }
    if (canLogIn and withClickSound(isEnterClicked or formKey == KeyInput::Kind::Enter, UiSound::Confirm)) {
        ctx().myPlayerName = loginField.text;
        ctx().password = passwordField.text;
        if (canRememberPassword()) { ctx().credentialToRemember.emplace(ctx().myPlayerName, ctx().password); }
        ctx().isLoginPending = true;
        ctx().pendingSince = ctx().window.GetTime();
        wasLoginPending = true; // the answer may come before the next frame
        // what was told stays until the answer, which tells what is next: nothing is told in between for a moment
        saveToLocalStoragePlayerName();
        setupWebsocket();
    }
}

// What the player is told under the fields of the sign-up: what the server didn't accept, or what is wrong with what
// they have typed so far (the rules, shown only when broken); when nothing is, the first step that is not done yet:
// the name and the password (asked for together, as in the login; the name alone when the password is chosen), the
// password, the password again, or the account can be made
[[nodiscard]] auto signUpHint(const SignUp& signUp, const PlayerNameView name) -> LoginHint
{
    if (isWaitShown(signUp.isPending)) { return {GameText::SigningUp}; }
    if (signUp.error != GameText::None) { return {signUp.error, true}; }
    const auto isNameValid = isValidPlayerName(name);
    const auto isPasswordValid = isValidPassword(signUp.password.text);
    if (not std::empty(name) and not isNameValid) { return {GameText::NameRules, true}; }
    if (not std::empty(signUp.password.text) and not isPasswordValid) { return {GameText::PasswordRules, true}; }
    if (isPasswordTheName(name, signUp.password.text)) { return {GameText::PasswordIsName, true}; }
    if (not std::empty(signUp.confirmation.text) and signUp.confirmation.text != signUp.password.text) {
        return {GameText::PasswordsDiffer, true};
    }
    // the first step that is not done yet
    if (not isNameValid) { return {isPasswordValid ? GameText::ChooseName : GameText::ChooseNameAndPassword}; }
    if (not isPasswordValid) { return {GameText::ChoosePassword}; }
    if (signUp.confirmation.text != signUp.password.text) { return {GameText::RepeatPassword}; }
    return {GameText::PressCreateToSignUp};
}

// The window of the terms of use: as wide as a comfortable line of the text, from under the title of the game down to
// the margin of the screen. The text is inside a frame, with the scroll bar at its right edge.
inline constexpr auto TermsWindowW = VirtualW / 2.f;
inline constexpr auto TermsTextInsetX = 40.f; // from the left edge of the frame
inline constexpr auto TermsTextInsetY = 28.f; // above the text, and under it when it is scrolled to the end
inline constexpr auto TextBarInset = 8.f; // between the scroll bar and the frame
inline constexpr auto TextBarGap = 16.f; // between the text and the scroll bar
inline constexpr auto TextBarSpace = TextBarGap + static_cast<float>(ScrollBarWidth) + TextBarInset;
inline constexpr auto TermsTextW = TermsWindowW - layout::Pad * 2.f - TermsTextInsetX - TextBarSpace;

// How the lines of a kind of block are drawn: the font, its size and the height of a line
struct MarkdownStyle {
    const r::Font& font;
    float fontSize{};
    float lineH{};
};

[[nodiscard]] auto markdownStyle(const MarkdownLine::Kind kind) -> MarkdownStyle
{
    // the text is in the font of its size; the title and the headings are larger, of the larger font made smaller
    const auto textSize = ctx().fontSizeS();
    switch (kind) {
    case MarkdownLine::Kind::Title: return {ctx().fontM, textSize * 1.6f, textSize * 2.1f};
    case MarkdownLine::Kind::Heading: return {ctx().fontM, textSize * 1.25f, textSize * 1.7f};
    case MarkdownLine::Kind::Note:
    case MarkdownLine::Kind::Text:
    case MarkdownLine::Kind::Item: break;
    }
    return {ctx().fontS, textSize, textSize * 1.45f};
}

[[nodiscard]] auto markdownColor(const MarkdownLine::Kind kind) -> r::Color
{
    switch (kind) {
    case MarkdownLine::Kind::Heading: return yellowColor();
    case MarkdownLine::Kind::Note: return mutedTextColor(TEXTBOX);
    case MarkdownLine::Kind::Title:
    case MarkdownLine::Kind::Text:
    case MarkdownLine::Kind::Item: break;
    }
    return getGuiColor(LABEL, TEXT_COLOR_NORMAL);
}

// Wrap at spaces, or between UTF-8 characters for an oversized word. Identify HTTPS links before wrapping so
// every fragment of a long link opens the full address, without any punctuation that ends the sentence.
[[nodiscard]] auto wrapMarkdownBlock(
    const r::Font& font, const float fontSize, const std::string_view text, const float width)
    -> std::vector<MarkdownLine>
{
    const auto measure = [&](const std::string& part) { return font.MeasureText(part, fontSize, FontSpacing).x; };
    const auto spaceW = measure(" ") + FontSpacing * 2.f;
    auto lines = std::vector<MarkdownLine>{};
    auto line = MarkdownLine{};
    const auto finishLine = [&] {
        if (not line.spans.empty()) { lines.push_back(std::exchange(line, {})); }
    };
    for (auto&& part : text | rv::split(' ')) {
        const auto word = part | ToString;
        if (word.empty()) { continue; }
        const auto wordW = measure(word);
        if (line.width + spaceW + wordW > width) { finishLine(); }
        const auto link = word.find("https://"sv);
        auto linkEnd = word.size();
        while (linkEnd > link and ".,;:!?)"sv.contains(word[linkEnd - 1])) { --linkEnd; }
        const auto url = link == std::string::npos ? std::string{} : word.substr(link, linkEnd - link);
        for (auto first = 0uz; first < word.size();) {
            auto end = word.size();
            if (wordW > width) {
                end = nextCharacter(word, first);
                while (end < word.size()) {
                    const auto next = nextCharacter(word, end);
                    if (measure(word.substr(first, next - first)) > width) { break; }
                    end = next;
                }
            }
            // A word can contain three spans: punctuation before a link, the link itself and punctuation after it.
            auto x = line.spans.empty() ? 0.f : line.width + spaceW;
            for (auto begin = first; begin < end;) {
                const auto isLink = begin >= link and begin < linkEnd;
                const auto stop = std::min(end, begin < link ? link : isLink ? linkEnd : end);
                auto piece = word.substr(begin, stop - begin);
                const auto w = begin == 0 and stop == word.size() ? wordW : measure(piece);
                line.spans.push_back({std::move(piece), x, w, isLink ? url : std::string{}});
                line.width = x + w;
                x = line.width + FontSpacing;
                begin = stop;
            }
            first = end;
            if (first < word.size()) { finishLine(); }
        }
    }
    finishLine();
    return lines;
}

// A page of the web, in a new tab of the browser (as the statistics are opened), which can't reach back to the game
auto openUrl(const std::string& url) -> void
{
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM({ window.open(UTF8ToString($0), "_blank", "noopener"); }, url.c_str());
#pragma GCC diagnostic pop
    // clang-format on
}

[[nodiscard]] auto layOutMarkdown(const std::string_view text, const float width) -> MarkdownLayout
{
    using Kind = MarkdownLine::Kind;
    static constexpr auto prefixes = std::array{
        std::pair{"## "sv, Kind::Heading},
        std::pair{"# "sv, Kind::Title},
        std::pair{"> "sv, Kind::Note},
        std::pair{"- "sv, Kind::Item}};
    // the space between two blocks, in lines of the text
    const auto gap = [](const Kind previous, const Kind kind) {
        if (kind == Kind::Heading) { return 1.1f; }
        if (previous == Kind::Heading) { return 0.25f; }
        if (previous == Kind::Title) { return 0.f; } // the note under the title
        if (previous == Kind::Note or kind == Kind::Note) { return 1.f; }
        if (previous == Kind::Item and kind == Kind::Item) { return 0.3f; }
        return 0.55f;
    };
    const auto textLineH = markdownStyle(Kind::Text).lineH;
    auto layout = MarkdownLayout{};
    auto previous = std::optional<Kind>{};
    for (auto&& part : text | rv::split('\n')) {
        auto block = part | ToString;
        if (not std::empty(block) and block.back() == '\r') { block.pop_back(); }
        if (std::empty(block)) { continue; }
        auto kind = Kind::Text;
        if (const auto it = rng::find_if(prefixes, [&](auto&& prefix) { return block.starts_with(prefix.first); });
            it != std::end(prefixes)) {
            kind = it->second;
            block.erase(0, std::size(it->first));
        }
        const auto [font, fontSize, lineH] = markdownStyle(kind);
        const auto indent = kind == Kind::Item ? fontSize * 1.5f : 0.f;
        auto lines = wrapMarkdownBlock(font, fontSize, block, width - indent);
        if (lines.empty()) { continue; }
        if (previous) { layout.height += gap(*previous, kind) * textLineH; }
        for (auto&& [i, line] : lines | rv::enumerate) {
            line.kind = kind;
            line.pos = r::Vector2{indent, layout.height};
            line.width += indent;
            line.isItemStart = kind == Kind::Item and i == 0;
            layout.lines.push_back(std::move(line));
            layout.height += lineH;
        }
        previous = kind;
    }
    return layout;
}

// The terms in the language of the player, laid out once for every language
[[nodiscard]] auto termsLayout() -> const MarkdownLayout&
{
    static auto layouts = std::array<std::optional<MarkdownLayout>, std::to_underlying(GameLang::Count)>{};
    auto& layout = layouts[std::to_underlying(ctx().lang)];
    if (not layout) { layout = layOutMarkdown(termsOfUse(ctx().lang), TermsTextW); }
    return *layout;
}

// Scroll with the wheel, the keys, the bar or by dragging the text itself. A click on a link opens it in a new
// tab. Return whether a drag was in progress so releasing it over a button doesn't press that button.
[[nodiscard]] auto drawMarkdown(
    const WindowId id,
    const r::Rectangle& window,
    const r::Rectangle& frame,
    const r::Vector2 inset,
    const MarkdownLayout& layout,
    MarkdownView& view,
    const bool isWarning = false) -> bool
{
    using Drag = MarkdownView::Drag;
    using Kind = MarkdownLine::Kind;
    static constexpr auto barW = static_cast<float>(ScrollBarWidth);
    const auto textLineH = markdownStyle(Kind::Text).lineH;
    const auto maxScroll = std::max(0.f, layout.height + inset.y * 2.f - frame.height);
    const auto track = r::Rectangle{
        frame.x + frame.width - TextBarInset - barW, frame.y + TextBarInset, barW, frame.height - TextBarInset * 2.f};
    // the thumb is as long as the part of the text that is seen, as long as two widths of the bar at least
    const auto thumbH
        = std::min(track.height, std::max(track.height * frame.height / (frame.height + maxScroll), barW * 2.f));
    const auto thumbAt = [&](const float scroll) {
        return r::Rectangle{
            track.x, track.y + (maxScroll > 0.f ? (track.height - thumbH) * scroll / maxScroll : 0.f), barW, thumbH};
    };
    // the bar is grabbed a little beside it as well, up to the frame
    const auto barArea = r::Rectangle{
        track.x - TextBarGap * 0.5f, frame.y, frame.x + frame.width - track.x + TextBarGap * 0.5f, frame.height};

    // The scroll, before anything is drawn: what is shown is where it is in this frame. A window over this one (the
    // settings) takes the mouse, and one that takes the keys, the keys.
    const auto mousePos = r::Mouse::GetPosition();
    const auto isMouseFree = ownsMouse(id);
    const auto isKeyboard = hasKeyboard(id);
    const auto wasDragged = view.drag != Drag::None;
    if (r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON) and isMouseFree) {
        if (const auto thumb = thumbAt(view.scroll); maxScroll > 0.f and mousePos.CheckCollision(barArea)) {
            view.drag = Drag::Thumb;
            // the thumb is held where it is grabbed; clicked elsewhere on the bar, its middle comes to the mouse
            const auto isOnThumb = mousePos.y >= thumb.y and mousePos.y <= thumb.y + thumb.height;
            view.grabY = isOnThumb ? mousePos.y - thumb.y : thumbH * 0.5f;
        } else if (mousePos.CheckCollision(frame)) {
            view.drag = Drag::Text;
            view.grabY = mousePos.y + view.scroll;
            view.pressPos = mousePos;
        }
    }
    // the text pressed and released at about the same place: a click, not a drag, which opens a link under the mouse
    static constexpr auto clickSlop = 12.f;
    const auto isTextClicked = view.drag == Drag::Text
        and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON)
        and mousePos.Distance(view.pressPos) <= clickSlop;
    if (not r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON)) { view.drag = Drag::None; }
    switch (view.drag) {
    case Drag::None: break;
    case Drag::Text: view.scroll = view.grabY - mousePos.y; break;
    case Drag::Thumb:
        if (track.height > thumbH) {
            view.scroll = (mousePos.y - view.grabY - track.y) / (track.height - thumbH) * maxScroll;
        }
        break;
    }
    if (const auto wheel = r::Mouse::GetWheelMove(); wheel != 0.f and isMouseFree and mousePos.CheckCollision(window)) {
        view.scroll -= wheel * textLineH * 3.f;
    }
    // a page down leaves the last line of the previous one in sight
    const auto pageH = frame.height - inset.y * 2.f - textLineH;
    const auto isKeyPressed = [&](const KeyboardKey key) {
        return isKeyboard and (r::Keyboard::IsKeyPressed(key) or IsKeyPressedRepeat(key));
    };
    if (isKeyPressed(KEY_DOWN)) { view.scroll += textLineH; }
    if (isKeyPressed(KEY_UP)) { view.scroll -= textLineH; }
    if (isKeyPressed(KEY_PAGE_DOWN)) { view.scroll += pageH; }
    if (isKeyPressed(KEY_PAGE_UP)) { view.scroll -= pageH; }
    if (isKeyboard and r::Keyboard::IsKeyPressed(KEY_HOME)) { view.scroll = 0.f; }
    if (isKeyboard and r::Keyboard::IsKeyPressed(KEY_END)) { view.scroll = maxScroll; }
    view.scroll = std::clamp(view.scroll, 0.f, maxScroll);
    view.isRead = view.isRead or view.scroll >= maxScroll - 1.f;

    // the text, cut at the frame, which fades at an edge where there is more of it
    const auto textW = frame.width - inset.x - (maxScroll > 0.f ? TextBarSpace : 0.f);
    const auto textY = frame.y + std::max(inset.y, (frame.height - layout.height) * 0.5f) - view.scroll;
    beginClip(frame.x, frame.y, frame.width, frame.height);
    for (const auto& line : layout.lines) {
        const auto [font, fontSize, lineH] = markdownStyle(line.kind);
        const auto top = textY + line.pos.y;
        if (top + lineH < frame.y or top > frame.y + frame.height) { continue; }
        const auto centered = layout.lines.size() == 1 or line.kind == Kind::Title or line.kind == Kind::Note;
        const auto textX = frame.x + inset.x + (centered ? (textW - line.width) * 0.5f : 0.f);
        const auto ink = isWarning ? redColor() : markdownColor(line.kind);
        const auto glyphsTop = top + (lineH - fontSize) * 0.5f;
        for (const auto& span : line.spans) {
            const auto pos = r::Vector2{textX + line.pos.x + span.x, glyphsTop};
            if (std::empty(span.url)) {
                font.DrawText(span.text, pos, fontSize, FontSpacing, ink);
                continue;
            }
            // a link is underlined and lighter under the mouse; a click on it opens it in a new tab
            const auto linkRect = r::Rectangle{pos.x, top, span.width, lineH};
            const auto isUnderMouse
                = isMouseFree and mousePos.CheckCollision(frame) and mousePos.CheckCollision(linkRect);
            const auto color
                = getGuiColor(isUnderMouse and view.drag == Drag::None ? TEXT_COLOR_FOCUSED : BORDER_COLOR_FOCUSED);
            font.DrawText(span.text, pos, fontSize, FontSpacing, color);
            const auto underlineY = glyphsTop + fontSize * 0.92f;
            DrawRectangleV({pos.x, underlineY}, {span.width, 1.5f}, color);
            if (withClickSound(isTextClicked and isUnderMouse, UiSound::Open)) { openUrl(span.url); }
        }
        if (line.isItemStart) { // in the middle of the indent, at the height of the middle of a small letter
            smooth::fillCircle(
                {textX + fontSize * 0.6f, glyphsTop + fontSize * 0.56f}, fontSize * 0.14f, yellowColor());
        }
    }
    const auto background = getGuiColor(BACKGROUND_COLOR);
    const auto fadeX = static_cast<int>(frame.x + 1.f);
    const auto fadeW = static_cast<int>(barArea.x - frame.x - 1.f);
    const auto fadeH = static_cast<int>(textLineH);
    if (view.scroll > 0.f) {
        DrawRectangleGradientV(fadeX, static_cast<int>(frame.y + 1.f), fadeW, fadeH, background, Fade(background, 0.f));
    }
    if (view.scroll < maxScroll) {
        const auto fadeY = static_cast<int>(frame.y + frame.height - 1.f) - fadeH;
        DrawRectangleGradientV(fadeX, fadeY, fadeW, fadeH, Fade(background, 0.f), background);
    }
    EndScissorMode();
    if (maxScroll > 0.f) {
        const auto state = view.drag == Drag::Thumb            ? STATE_PRESSED
            : isMouseFree and mousePos.CheckCollision(barArea) ? STATE_FOCUSED
                                                               : STATE_NORMAL;
        roundedWindowUi::drawScrollRail(track, thumbAt(view.scroll), state);
    }
    return wasDragged;
}

enum class TermsAnswer : std::uint8_t {
    None,
    Accepted,
    Declined,
};

// At sign-up or the first login, the player must read to the end before accepting the terms.
[[nodiscard]] auto drawTermsWindow(
    const WindowId id, const float reservedTop, MarkdownView& terms, const GameText title) -> TermsAnswer
{
    static constexpr auto pad = layout::Pad;
    static constexpr auto buttonH = layout::ControlH;
    static constexpr auto buttonW = layout::ButtonW;
    const auto windowY = reservedTop + BorderMargin * 0.75f;
    const auto window
        = r::Rectangle{(VirtualW - TermsWindowW) * 0.5f, windowY, TermsWindowW, VirtualH - BorderMargin - windowY};
    if (roundedWindowUi::drawChrome(id, window, title, TermsIcon)) { return TermsAnswer::Declined; }
    addWindowRect(id, window);
    const auto frame = roundedWindowUi::messageArea(window);
    const auto wasDragged = drawMarkdown(id, window, frame, {TermsTextInsetX, TermsTextInsetY}, termsLayout(), terms);
    strokeInsetRoundedRectangle(frame, 12.f, 1.f, getGuiColor(LINE_COLOR));

    // the buttons at the right, and what to do next in the middle of the room to their left
    const auto buttonY = window.y + window.height - pad - buttonH;
    const auto declineButton = r::Rectangle{window.x + window.width - pad - buttonW, buttonY, buttonW, buttonH};
    const auto acceptButton = r::Rectangle{declineButton.x - pad - buttonW, buttonY, buttonW, buttonH};
    drawLoginHint(
        {window.x + pad, buttonY, acceptButton.x - window.x - pad * 2.f, buttonH},
        {terms.isRead ? GameText::PressAcceptToContinue : GameText::ReadTermsToAccept});
    const auto [isAcceptClicked, isDeclineClicked] = withGuiFont(ctx().fontS, [&] {
        const auto acceptText = ctx().localizeText(GameText::ACCEPT);
        const auto declineText = ctx().localizeText(GameText::DECLINE);
        const auto isAccepted = withGuiState(
            STATE_DISABLED, not terms.isRead, [&] { return drawRoundedButtonInput(acceptButton, acceptText.c_str()); });
        const auto isDeclined = drawRoundedButtonInput(declineButton, declineText.c_str());
        // a drag of the text that ends over a button doesn't press it
        return std::pair{isAccepted and not wasDragged, isDeclined and not wasDragged};
    });
    if (withClickSound(isDeclineClicked, UiSound::Cancel)) { return TermsAnswer::Declined; }
    const auto isEnterPressed
        = hasKeyboard(id) and (r::Keyboard::IsKeyPressed(KEY_ENTER) or r::Keyboard::IsKeyPressed(KEY_KP_ENTER));
    if (terms.isRead and withClickSound(isAcceptClicked or isEnterPressed, UiSound::Confirm)) {
        return TermsAnswer::Accepted;
    }
    return TermsAnswer::None;
}

// A new player signs up: the terms of use first (`drawTermsWindow`), then the window of the login, with the name and
// the password twice. Only what a name or a password may have can be typed (see `isValidPlayerName`,
// `isValidPassword`).
auto drawSignUpScreen(const float reservedTop) -> void
{
    auto& signUp = ctx().signUp;
    if (ctx().isLoggedIn or ctx().isLoginInProgress or not signUp.isVisible) { return; }
    // the click that has shown it is not for it
    if (std::exchange(signUp.isJustShown, false)) { return; }
    if (not signUp.areTermsAccepted) {
        switch (drawTermsWindow(WindowId::SignUp, reservedTop, signUp.terms, GameText::SignUp)) {
        case TermsAnswer::None: break;
        case TermsAnswer::Accepted: signUp.areTermsAccepted = true; break;
        case TermsAnswer::Declined: signUp = {}; break; // the login is shown again
        }
        return;
    }
    using Field = SignUp::Field;
    static constexpr auto pad = layout::Pad;
    static constexpr auto fieldH = layout::ControlH;
    static constexpr auto buttonH = layout::ControlH;
    static constexpr auto headerH = roundedWindowUi::HeaderH;
    static constexpr auto hintH = layout::HintH;
    static constexpr auto eyeGap = layout::IconGap;
    // as wide as the window of the login and with the same bottom, taller
    static constexpr auto loginWindowH = LoginWindowHeight;
    static constexpr auto windowW = LoginWindowWidth;
    static constexpr auto windowH = headerH + pad + fieldH * 3.f + layout::Gap * 2.f + pad + hintH + buttonH + pad;
    static const auto window = r::Rectangle{
        (VirtualW - windowW) * 0.5f, (VirtualH + loginWindowH) * 0.5f - LoginWindowShiftY - windowH, windowW, windowH};
    const auto fieldRect = [](const Field field) {
        const auto y
            = window.y + headerH + pad + (fieldH + layout::Gap) * static_cast<float>(std::to_underlying(field));
        // the passwords leave room for the eye
        const auto w = window.width - pad * 2.f - (field == Field::Password ? eyeGap + fieldH : 0.f);
        return r::Rectangle{window.x + pad, y, w, fieldH};
    };
    const auto bufferOf = [&](const Field field) -> TextField& {
        switch (field) {
        case Field::Name: return signUp.name;
        case Field::Password: return signUp.password;
        case Field::Confirmation: break;
        }
        return signUp.confirmation;
    };
    const auto mousePos = r::Mouse::GetPosition();
    // the mouse of the window on top under it, the keys of the window on top that takes them
    const auto isClicked = [&](const r::Rectangle& rect) {
        return ownsMouse(WindowId::SignUp)
            and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)
            and mousePos.CheckCollision(rect);
    };
    const auto isKeyboard = hasKeyboard(WindowId::SignUp);
    static constexpr auto fields = std::array{Field::Name, Field::Password, Field::Confirmation};
    // the field clicked is the one typed in
    for (const auto field : fields) {
        if (isClicked(fieldRect(field)) or ctx().keyInputs.pendingTouch.field == &bufferOf(field)) {
            signUp.activeField = field;
        }
    }

    const auto switchButton = loginSwitchButtonRect(window);
    const auto edit = std::invoke([&] {
        if (not isKeyboard or signUp.isPending) { return TextEdit{}; }
        if (signUp.activeField == Field::Name) { return editTextField(signUp.name, false, isSignUpNameCharacter); }
        return editTextField(bufferOf(signUp.activeField), true, asciiCharacters(MaxPasswordLength));
    });
    if (edit.isChanged) { signUp.error = GameText::None; }
    const auto step = [&](const std::size_t by) {
        const auto next = (static_cast<std::size_t>(std::to_underlying(signUp.activeField)) + by) % std::size(fields);
        signUp.activeField = fields[next];
    };
    if (edit.formKey == KeyInput::Kind::Up or edit.formKey == KeyInput::Kind::ShiftTab) {
        step(std::size(fields) - 1);
    } else if (edit.formKey == KeyInput::Kind::Down or edit.formKey == KeyInput::Kind::Tab) {
        step(1);
    }

    // a separator at the end is one that is being typed: the name is without it
    const auto& nameText = signUp.name.text;
    const auto isSeparatorLast = not std::empty(nameText) and isNameSeparator(nameText.back());
    const auto name = PlayerNameView{nameText}.substr(0, std::size(nameText) - (isSeparatorLast ? 1 : 0));
    const auto& password = signUp.password.text;
    const auto canSignUp = not signUp.isPending
        and isValidPlayerName(name)
        and isValidPassword(password)
        and not isPasswordTheName(name, password)
        and signUp.confirmation.text == password;
    if (edit.formKey == KeyInput::Kind::Enter and not canSignUp) {
        if (signUp.activeField == Field::Name and isValidPlayerName(name)) {
            signUp.activeField = Field::Password;
        } else if (
            signUp.activeField == Field::Password
            and isValidPassword(password)
            and not isPasswordTheName(name, password)) {
            signUp.activeField = Field::Confirmation;
        }
    }

    roundedWindowUi::drawChrome(
        WindowId::SignUp, window, GameText::SignUp, SignUpIcon, roundedWindowUi::CloseButton::Hidden);
    addWindowRect(WindowId::SignUp, window);
    addWindowRect(WindowId::SignUp, switchButton);
    const auto drawField = [&](const Field field, const GameText placeholder) {
        const auto isActive = isKeyboard and not signUp.isPending and signUp.activeField == field;
        const auto isSecret = field != Field::Name and not signUp.isPasswordShown;
        const auto meta = TextFieldMeta{
            .window = WindowId::SignUp,
            .kind = field == Field::Name ? TextFieldKind::Identifier : TextFieldKind::Password,
            .enterKey = field == Field::Confirmation or canSignUp ? EnterKeyKind::Go : EnterKeyKind::Next,
            .maxLength = field == Field::Name ? MaxPlayerNameLength : MaxPasswordLength,
            .isEditable = not signUp.isPending};
        drawInputField(fieldRect(field), bufferOf(field), isSecret, isActive, placeholder, meta);
    };
    drawField(Field::Name, GameText::PlayerName);
    drawField(Field::Password, GameText::Password);
    drawField(Field::Confirmation, GameText::ConfirmPassword);

    const auto passwordRect = fieldRect(Field::Password);
    const auto eye = r::Rectangle{passwordRect.x + passwordRect.width + eyeGap, passwordRect.y, fieldH, fieldH};
    drawPasswordToggle(WindowId::SignUp, eye, signUp.isPasswordShown);

    const auto confirmationRect = fieldRect(Field::Confirmation);
    drawLoginHint(
        {window.x + pad * 0.5f, confirmationRect.y + confirmationRect.height, window.width - pad, hintH + pad},
        signUpHint(signUp, name),
        isWaitShown(signUp.isPending) ? GameText::None : GameText::HaveAccountLogIn);

    const auto button
        = r::Rectangle{window.x + pad, window.y + window.height - buttonH - pad, window.width - pad * 2.f, buttonH};
    const auto isSubmitted = withGuiFont(ctx().fontS, [&] {
        const auto createText = ctx().localizeText(GameText::CreateAccount);
        const auto isDisabled = not canSignUp and (not signUp.isPending or isWaitShown(true));
        return withGuiState(
            STATE_DISABLED, isDisabled, [&] { return drawRoundedButtonInput(button, createText.c_str()); });
    });
    if (withGuiFont(ctx().fontS, [&] {
            const auto loginText = ctx().localizeText(GameText::LoginButton);
            return drawRoundedButton(switchButton, loginText.c_str(), UiSound::Close);
        })) {
        signUp = {};
        return;
    }
    if (canSignUp and withClickSound(isSubmitted or edit.formKey == KeyInput::Kind::Enter, UiSound::Confirm)) {
        signUp.isPending = true;
        ctx().pendingSince = ctx().window.GetTime();
        // what was told stays until the answer, as in the login
        ctx().myPlayerName = PlayerName{name};
        ctx().password = password;
        if (canRememberPassword()) { ctx().credentialToRemember.emplace(ctx().myPlayerName, ctx().password); }
        saveToLocalStoragePlayerName();
        setupWebsocket();
    }
}

// The terms of use at a login are declined (DECLINE, the cross of the window, Escape): the player isn't logged in, and
// is told why at the window of the login (the token stays: the next login with it asks again)
auto declineLoginTerms() -> void
{
    ctx().loginTerms = {};
    ctx().password.clear();
    ctx().isLoginInProgress = false; // the window of the login is shown again
    failLogin(GameText::AcceptTermsToLogIn);
}

// A user who hasn't accepted the terms of use yet, at a login with the password or the token: the server has asked
// them to accept the terms first. Accepted, the login is sent again, with them accepted; declined, see
// `declineLoginTerms`.
auto drawLoginTerms(const float reservedTop) -> void
{
    auto& loginTerms = ctx().loginTerms;
    if (ctx().isLoggedIn or not loginTerms.isVisible) { return; }
    const auto answer = drawTermsWindow(WindowId::LoginTerms, reservedTop, loginTerms.window, GameText::Login);
    if (answer == TermsAnswer::None) { return; }
    if (answer == TermsAnswer::Accepted) {
        loginTerms = {};
        // on a new connection: the password, kept until now, or the token
        ctx().acceptTermsOnLogin = true;
        setupWebsocket();
        return;
    }
    declineLoginTerms();
}

[[nodiscard]] constexpr auto makeMessageBoxRect(const r::Vector2 pos) noexcept -> r::Rectangle
{
    using namespace roundedWindowUi;
    return {pos.x - MessageBoxW * 0.5f, pos.y - MessageBoxH * 0.5f, MessageBoxW, MessageBoxH};
}

[[nodiscard]] constexpr auto makeMessageBoxRectFromTopLeft(const r::Vector2 pos) noexcept -> r::Rectangle
{ return {pos.x, pos.y, roundedWindowUi::MessageBoxW, roundedWindowUi::MessageBoxH}; }

[[nodiscard]] auto scoreSheetRect() noexcept -> r::Rectangle
{
    if (isFourPlayerGame()) {
        static constexpr auto sheetS = VirtualH * 0.5f * 1.38f;
        static constexpr auto centerY = VirtualH * 0.5f + 24.f;
        return {VirtualW * 0.5f - sheetS * 0.5f, centerY - sheetS * 0.5f, sheetS, sheetS};
    }
    static const auto center = r::Vector2{VirtualW * 0.5f, VirtualH * 0.5f};
    static const auto sheetS = center.y * 1.45f;
    static const auto sheet = r::Vector2{center.x - sheetS * 0.5f, center.y - sheetS * 0.5f};
    return {sheet.x, sheet.y, sheetS, sheetS};
}

// Plain notices and those naming a player use the same centered lines. Grow the box only when the wrapped text
// needs more room, and use the resulting bounds for hit testing.
[[nodiscard]] auto drawNoticeMessageBox(
    const WindowId id,
    r::Rectangle box,
    const GameText title,
    const PartyNoticeText& message,
    const std::string& buttons,
    const char* icon) -> int
{
    const auto& font = ctx().fontS;
    const auto size = getGuiTextSize();
    const auto lineH = roundedWindowUi::messageLineHeight();
    const auto color = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    const auto area = roundedWindowUi::messageArea(box);
    const auto width = area.width - 8.f;
    const auto lines = std::invoke([&] {
        if (const auto* plain = std::get_if<std::string>(&message)) {
            return wrapColoredText(font, size, {{*plain, color}}, width);
        }
        const auto& named = std::get<PlayerNoticeText>(message);
        return wrapWithName(font, size, ctx().localizeText(named.format), named.name, color, yellowColor(), width);
    });
    const auto textH = lineH * static_cast<float>(lines.size());
    box.height += std::max(0.f, textH - area.height);
    const auto clicked
        = roundedWindowUi::drawMessageBoxBody(id, box, title, buttons, icon, [&](const r::Rectangle& body) {
              drawCenteredLines(font, size, lines, body, body.y + (body.height - textH) * 0.5f, lineH);
          });
    if (clicked == PREF_NO_CLICK) { addWindowRect(id, box); }
    return clicked;
}

// A change of MMR (a penalty, negative, or a share of one) as the windows of the end of a game tell it, in `color`
// (red for the one who pays it), at the end of the text that announces it, with its period in `textColor`
[[nodiscard]] auto mmrChangeRuns(const std::int32_t change, const r::Color color, const r::Color textColor)
    -> ColoredLine
{
    const auto text = change < 0 ? GameText::MmrPenalty : GameText::MmrBonus;
    return {{fmt::format(fmt::runtime(ctx().localizeText(text)), std::abs(change)), color}, {".", textColor}};
}

// The question before abandoning a game: whether to, that the game ends for everyone with the deals played, and what
// it costs in a match, in red, as the window after it tells the others (nothing in a party)
struct AbandonQuestion {
    std::vector<ColoredLine> question;
    std::vector<ColoredLine> lines;
    float height{};
};

[[nodiscard]] auto abandonQuestion() -> AbandonQuestion
{
    using namespace roundedWindowUi;
    const auto& font = ctx().fontS;
    const auto fontSize = ctx().fontSizeS();
    const auto lineH = messageLineHeight();
    const auto textW = LogoutMessage::windowBoxW - layout::Pad * 2.f;
    const auto color = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    const auto wrap = [&](const GameText text, const ColoredLine& tail = {}) {
        return wrapWithName(font, fontSize, ctx().localizeText(text), {}, color, color, textW, tail);
    };
    auto result = AbandonQuestion{};
    if (isPractice()) {
        result.question = wrap(GameText::PracticeLeaveQuestion);
        if (hasOtherHuman()) { result.lines = wrap(GameText::AbandonEndsGame); }
    } else {
        const auto penalty = ctx().partyKind == PartyKind::MATCH ? AbandonmentPenalty : 0;
        result.question = wrap(GameText::AbandonGameQuestion);
        result.lines = wrap(GameText::AbandonEndsGame);
        const auto last = penalty > 0 ? wrap(GameText::AbandonPenaltyForMe, mmrChangeRuns(-penalty, redColor(), color))
                                      : wrap(GameText::NoMmrPenalty);
        result.lines.insert(std::end(result.lines), std::begin(last), std::end(last));
    }
    const auto lines = static_cast<float>(std::size(result.question) + std::size(result.lines));
    result.height = HeaderH + layout::Pad * 2.f + lineH * lines + Gap + layout::ControlH;
    return result;
}

[[nodiscard]] auto logoutMessageRect() noexcept -> r::Rectangle
{
    auto rect = makeMessageBoxRectFromTopLeft(ctx().logoutMessage.windowBoxPos);
    if (ctx().logoutMessage.mode == LogoutMode::AbandonGame) { rect.height = abandonQuestion().height; }
    return rect;
}

[[nodiscard]] auto currentLogoutMode() -> LogoutMode
{ return ctx().isGameStarted ? LogoutMode::AbandonGame : LogoutMode::LogOut; }

[[nodiscard]] auto talonDiscardPopUpRect() noexcept -> r::Rectangle
{ return makeMessageBoxRectFromTopLeft(ctx().talonDiscardPopUp.windowBoxPos); }

[[nodiscard]] constexpr auto hasArea(const r::Rectangle& rect) noexcept -> bool
{ return rect.width > 0.f and rect.height > 0.f; }

// The room of the lobby between the title of the game and its players (with their title), where its pop-ups go
[[nodiscard]] auto lobbyRoom() -> std::pair<float, float>
{ return {std::max(layout::TopY, ctx().titleBottom + layout::Gap), ctx().lobbyTop - layout::Gap}; }

// A window of `height` in the middle of that room, if it fits there
[[nodiscard]] auto lobbyRoomY(const float height) -> std::optional<float>
{
    const auto [top, bottom] = lobbyRoom();
    if (height > bottom - top) { return std::nullopt; }
    return top + (bottom - top - height) * 0.5f;
}

// Lobby pop-ups fit between the game title and the player tiles: in the middle of that room, shorter if it is short.
[[nodiscard]] auto lobbyPopUpRect() -> r::Rectangle
{
    const auto minH = roundedWindowUi::HeaderH + layout::ControlH + 3.f * layout::Pad + ctx().fontSizeS();
    auto rect = makeMessageBoxRect({VirtualW * 0.5f, layout::LobbyPopUpY});
    if (const auto y = lobbyRoomY(rect.height)) {
        rect.y = *y;
        return rect;
    }
    const auto [top, bottom] = lobbyRoom();
    rect.y = top;
    rect.height = std::max(minH, bottom - top);
    return rect;
}

// Where a message box goes at the table: where its decisions are
[[nodiscard]] auto tableMessageBoxRect() noexcept -> r::Rectangle
{
    return makeMessageBoxRectFromTopLeft(
        layout::tableQuestion(roundedWindowUi::MessageBoxW, roundedWindowUi::MessageBoxH));
}

// Where a question opens: in the lobby where its pop-ups are, between the title and the players; at the table where its
// decisions are (`layout::tableQuestion`)
[[nodiscard]] auto dialogPos(const float width, const float height) -> r::Vector2
{
    if (ctx().isGameStarted) { return layout::tableQuestion(width, height); }
    const auto rect = lobbyPopUpRect();
    return {(VirtualW - width) * 0.5f, rect.y};
}

// Where a form opens (the deletion of the account, the search of friends), which may be taller than a question: in the
// lobby in the middle between the title and the players as the questions, unless it would cover the players; then over
// them, just above their buttons (FIND MATCH, PLAY), which stay clear. At the table where its decisions are.
[[nodiscard]] auto formPos(const float width, const float height) -> r::Vector2
{
    if (ctx().isGameStarted or ctx().lobbyButtonsTop <= 0.f) { return layout::tableQuestion(width, height); }
    const auto x = (VirtualW - width) * 0.5f;
    if (const auto y = lobbyRoomY(height)) { return {x, *y}; }
    return {x, std::max(layout::TopY, ctx().lobbyButtonsTop - layout::Gap - height)};
}

// The player is logged out here (a logout, an account deleted): what the client knows of the session is forgotten and
// the connection is closed, the login window is shown. The token stays when it is still good (`keepsToken`): the server
// has ended the session, and the player may log in with it again later.
auto forgetSession(const char* const reason, const bool keepsToken) -> void
{
    if (not keepsToken) {
        ctx().authToken.clear();
        removeFromLocalStoragePlayerId();
        removeFromLocalStorageAuthToken();
        removeSessionCookies();
    }
    preventSilentPasswordAccess(); // the remembered password is offered, not used by itself
    ctx().isLoggedIn = false;
    ++ctx().gameEpoch; // what waits for a game to start, to be played or to end isn't of the next login
    clearGamePause();
    ctx().leavesMatch = false;
    ctx().lobbyAction = Context::LobbyAction::None;
    ctx().practiceReplay = {};
    ctx().logoutMessage.isVisible = false; // it doesn't come back with the next login
    ctx().gameOverWindow = {};
    ctx().sound.stopAllMusic();
    ctx().sound.withoutTableSounds();
    ctx().clear();
    ctx().scoreSheet.clear();
    // the games are of the player who logs out, not of the next one
    ctx().scoreboard.userGames.Clear();
    ctx().scoreboard.isVisible = false;
    ctx().isGameStarted = false;
    teardownAudioEngine();
    ctx().hasSubscription = false;
    ctx().deleteAccountWindow.hide();
    ctx().findFriendsWindow.hide();
    ctx().profileWindow.hide();
    ctx().announcementWindow.clear();
    emscripten_websocket_close(ctx().ws, 1000, reason);
}

// The confirmation of the toolbar's last button. In the lobby it logs out. During a game it leaves the game: the server
// ends it for everyone and answers with the player's new party (`handlePartyState`), or refuses (`drawPartyNotice`).
// It is closed, not turned into the other question, when the session ends or the game starts or ends meanwhile.
auto drawLogoutMessage() -> void
{
    auto& message = ctx().logoutMessage;
    if (not message.isVisible) { return; }
    const auto isAbandoning = message.mode == LogoutMode::AbandonGame;
    if (not ctx().isLoggedIn or message.mode != currentLogoutMode() or (isAbandoning and ctx().isGameOver)) {
        message.isVisible = false;
        return;
    }
    const auto buttons = std::format("{};{}", ctx().localizeText(GameText::Yes), ctx().localizeText(GameText::No));
    const auto clicked = withGuiFont(ctx().fontS, [&] {
        if (isAbandoning) {
            const auto question = abandonQuestion();
            auto rect = makeMessageBoxRectFromTopLeft(message.windowBoxPos);
            rect.height = question.height;
            const auto& font = ctx().fontS;
            const auto fontSize = ctx().fontSizeS();
            const auto lineH = roundedWindowUi::messageLineHeight();
            return roundedWindowUi::drawMessageBoxBody(
                WindowId::Logout,
                rect,
                isPractice() ? GameText::PracticeLeaveTitle : GameText::AbandonGameTitle,
                buttons,
                AbandonGameIcon,
                [&](const r::Rectangle& body) {
                    const auto y = drawCenteredLines(font, fontSize, question.question, body, body.y, lineH);
                    drawCenteredLines(font, fontSize, question.lines, body, y, lineH);
                });
        }
        return roundedWindowUi::drawMessageBox(
            WindowId::Logout,
            logoutMessageRect(),
            GameText::LogOut,
            ctx().localizeText(GameText::LogOutOfTheAccount),
            buttons,
            LogoutIcon);
    });
    if (clicked == PREF_NO_CLICK) { return; }
    message.isVisible = false;
    if (clicked != PREF_OK_CLICK) { return; } // No, or the cross of the window
    if (isAbandoning) {
        sendLeaveParty();
    } else {
        sendLogout();
        forgetSession("Logout");
    }
}

// The player deletes their account (from the settings): what goes is told, the password is typed again, and DELETE
// sends it. The server answers (`handleDeleteAccountResponse`): the player is logged out, or the window tells why not.
auto drawDeleteAccountWindow() -> void
{
    auto& window = ctx().deleteAccountWindow;
    if (not window.isVisible) { return; }
    if (not ctx().isLoggedIn) {
        window.hide();
        return;
    }
    // Escape closes it unless it is pending, see `windowTable`
    const auto isKeyboard = hasKeyboard(WindowId::DeleteAccount);
    static constexpr auto pad = layout::Pad;
    static constexpr auto rowH = layout::ControlH;
    const auto fontSize = ctx().fontSizeS();
    const auto lineH = roundedWindowUi::messageLineHeight();
    const auto lines = std::array{GameText::DeleteAccountWarning, GameText::DeleteAccountConfirm};
    // as wide as in the language where the text is the widest, so that it doesn't change with the language
    auto textW = 0.f;
    for (const auto lang : {GameLang::English, GameLang::Ukrainian, GameLang::Russian}) {
        for (const auto line : lines) {
            const auto text = std::string{localizeText(line, lang)};
            textW = std::max(textW, ctx().fontS.MeasureText(text, fontSize, FontSpacing).x);
        }
    }
    static constexpr auto gap = layout::Gap;
    const auto width = std::max(LoginWindowWidth, textW + pad * 2.f);
    const auto height = roundedWindowUi::HeaderH + pad * 2.f + gap * 3.f + lineH * 3.f + rowH * 2.f;
    // first over the players of the lobby and just above their buttons (FIND MATCH, PLAY), which stay clear; then where
    // the player moves it by its title bar
    if (not std::exchange(window.isPlaced, true)) { window.windowBoxPos = formPos(width, height); }
    window.windowBoxW = width;
    const auto box = r::Rectangle{window.windowBoxPos.x, window.windowBoxPos.y, width, height};
    window.windowBox = box;
    const auto inner = r::Rectangle{box.x + pad, box.y, box.width - pad * 2.f, box.height};
    auto y = box.y + roundedWindowUi::HeaderH + pad;
    const auto close
        = window.isPending ? roundedWindowUi::CloseButton::Disabled : roundedWindowUi::CloseButton::Enabled;
    if (roundedWindowUi::drawChrome(
            WindowId::DeleteAccount, box, GameText::DeleteAccountTitle, DeleteAccountIcon, close)) {
        window.hide();
        return;
    }
    for (const auto line : lines) {
        const auto text = ctx().localizeText(line);
        const auto w = ctx().fontS.MeasureText(text, fontSize, FontSpacing).x;
        ctx().fontS.DrawText(
            text,
            {inner.x + (inner.width - w) * 0.5f, y},
            fontSize,
            FontSpacing,
            getGuiColor(LABEL, TEXT_COLOR_NORMAL));
        y += lineH;
    }
    y += gap;
    // the password, and the eye that shows it, as in the login
    static constexpr auto eyeGap = layout::IconGap;
    const auto passwordBox = r::Rectangle{inner.x, y, inner.width - eyeGap - rowH, rowH};
    const auto eye = r::Rectangle{passwordBox.x + passwordBox.width + eyeGap, y, rowH, rowH};
    auto isEnterPressed = false;
    // users made with pref-cli aren't held to the rules of the passwords: only a bound
    static constexpr auto maxPasswordSize = 256uz;
    if (not window.isPending and isKeyboard) {
        const auto edit = editTextField(window.password, true, asciiCharacters(maxPasswordSize));
        if (edit.isChanged) { window.error = GameText::None; }
        isEnterPressed = edit.formKey == KeyInput::Kind::Enter;
    }
    drawInputField(
        passwordBox,
        window.password,
        not window.isPasswordShown,
        isKeyboard and not window.isPending,
        GameText::Password,
        {.window = WindowId::DeleteAccount,
         .kind = TextFieldKind::Password,
         .enterKey = EnterKeyKind::Done,
         .maxLength = maxPasswordSize,
         .isEditable = not window.isPending});
    drawPasswordToggle(WindowId::DeleteAccount, eye, window.isPasswordShown);
    y += rowH + gap;
    // only what the server didn't accept: an answer comes at once, a wait shown for it would flicker
    if (not window.isPending) { drawLoginHint({inner.x, y, inner.width, lineH}, LoginHint{window.error, true}); }
    y += lineH + gap;
    const auto buttonW = (inner.width - gap) * 0.5f;
    const auto deleteButton = r::Rectangle{inner.x, y, buttonW, rowH};
    const auto cancelButton = r::Rectangle{inner.x + buttonW + gap, y, buttonW, rowH};
    const auto canDelete = not window.isPending and not std::empty(window.password.text) and not ctx().isGameStarted;
    const auto [isDeleteClicked, isCancelClicked] = withGuiFont(ctx().fontS, [&] {
        const auto deleteText = ctx().localizeText(GameText::DeleteButton);
        const auto cancelText = ctx().localizeText(GameText::CancelButton);
        const auto isDelete = withGuiState(
            STATE_DISABLED, not canDelete, [&] { return drawRoundedButtonInput(deleteButton, deleteText.c_str()); });
        const auto isCancel = withGuiState(STATE_DISABLED, window.isPending, [&] {
            return drawRoundedButton(cancelButton, cancelText.c_str(), UiSound::Cancel);
        });
        return std::pair{isDelete, isCancel};
    });
    if (isCancelClicked and not window.isPending) {
        window.hide();
        return;
    }
    if (canDelete and withClickSound(isDeleteClicked or isEnterPressed, UiSound::Confirm)) {
        window.isPending = true;
        window.error = GameText::None;
        sendDeleteAccount(window.password.text);
    }
}

// The browser asks the player for an image (on the frame of the click, which lets a page do that), and makes a PNG of
// AvatarSize pixels of its center: the largest square in the middle, scaled. The PNG comes later, to
// `pref_on_avatar_file` (`onAvatarFile`), empty when the browser couldn't read the image. The browser decodes what
// the player picks, whatever its format: the client reads PNGs only.
auto chooseAvatarFile() -> void
{
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM({
        const size = $0;
        const deliver = (bytes) => Module.ccall('pref_on_avatar_file', null, ['array', 'number'], [bytes, bytes.length]);
        let input = document.getElementById('pref-avatar-input');
        if (!input) {
            input = document.createElement('input');
            input.id = 'pref-avatar-input';
            input.type = 'file';
            input.accept = 'image/*';
            input.style.display = 'none';
            document.body.appendChild(input);
        }
        input.onchange = () => {
            const file = input.files && input.files[0];
            input.value = "";
            if (!file) { return; }
            createImageBitmap(file)
                .then((bitmap) => {
                    const side = Math.min(bitmap.width, bitmap.height);
                    const canvas = document.createElement('canvas');
                    canvas.width = size;
                    canvas.height = size;
                    const context = canvas.getContext('2d');
                    context.imageSmoothingEnabled = true;
                    context.imageSmoothingQuality = 'high';
                    context.drawImage(bitmap, (bitmap.width - side) / 2, (bitmap.height - side) / 2, side, side,
                                      0, 0, size, size);
                    bitmap.close();
                    return new Promise((resolve) => canvas.toBlob(resolve, 'image/png'));
                })
                .then((blob) => (blob ? blob.arrayBuffer() : new ArrayBuffer(0)))
                .then((buffer) => deliver(new Uint8Array(buffer)))
                .catch(() => deliver(new Uint8Array(0)));
        };
        input.click();
    }, AvatarSize);
#pragma GCC diagnostic pop
    // clang-format on
}

// The image the player has picked, a PNG made by the browser (`chooseAvatarFile`): sent to the server, unless it isn't
// one, the browser couldn't read the image
auto onAvatarFile(std::string png) -> void
{
    auto& window = ctx().profileWindow;
    if (not window.isVisible or not ctx().isLoggedIn or window.isAvatarPending) { return; }
    PREF_DD(std::size(png));
    if (not isValidAvatarPng(png)) {
        window.avatarNotice = {GameText::InvalidImage, true};
        return;
    }
    if (not sendSetAvatar(png)) {
        window.avatarNotice = {GameText::ProfileNotChanged, true};
        return;
    }
    window.isAvatarPending = true;
    window.avatarNotice = {};
    window.avatarImage = std::move(png);
}

auto copyPlayerId(const std::string& id) -> void
{
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM({
        const id = UTF8ToString($0);
        // Clipboard API access requires a secure origin. The local game can also be served over HTTP.
        const copyFromSelection = () => {
            const previousFocus = document.activeElement;
            const field = document.createElement('textarea');
            field.value = id;
            field.readOnly = true;
            field.style.position = 'fixed';
            field.style.opacity = '0';
            document.body.appendChild(field);
            try {
                field.select();
                if (!document.execCommand('copy')) { console.warn('Could not copy the player ID'); }
            } catch (error) {
                console.warn('Could not copy the player ID', error);
            } finally {
                field.remove();
                previousFocus?.focus();
            }
        };
        if (navigator.clipboard?.writeText) {
            navigator.clipboard.writeText(id).catch(copyFromSelection);
        } else {
            copyFromSelection();
        }
    }, id.c_str());
#pragma GCC diagnostic pop
    // clang-format on
}

// The player changes their avatar, their name or their password (from the settings), each part on its own and
// answered on its own: UPLOAD asks the browser for an image (`chooseAvatarFile`), REMOVE removes the picture; CHANGE
// NAME sends the new name outside a game; CHANGE PASSWORD
// sends the current password and the new one, typed twice. Enter sends the part of the field typed in, Tab and the
// arrows go from field to field. Under each part, what the server didn't accept, or that it is done, as the deletion
// of the account tells.
auto drawProfileWindow() -> void
{
    using namespace roundedWindowUi;
    auto& window = ctx().profileWindow;
    if (not window.isVisible) { return; }
    if (not ctx().isLoggedIn) {
        window.hide();
        return;
    }
    // the keys are of the window on top that takes them, the mouse of the one under it; Escape closes it unless
    // something is sent and not answered yet (see `windowTable`)
    const auto isKeyboard = hasKeyboard(WindowId::Profile);
    const auto isMouse = ownsMouse(WindowId::Profile);
    using Field = ProfileWindow::Field;
    static constexpr auto fieldH = layout::ControlH;
    static constexpr auto actionH = layout::ControlH;
    static constexpr auto eyeGap = layout::IconGap;
    static constexpr auto avatarS = static_cast<float>(AvatarSize);
    static constexpr auto avatarActionGap = Gap;
    static constexpr auto avatarActionH = actionH; // the ID, UPLOAD and REMOVE beside the picture
    static constexpr auto avatarBlockH = std::max(avatarS, 3.f * avatarActionH + 2.f * avatarActionGap);
    static constexpr auto maxCurrentPassword = 256uz; // users made with pref-cli aren't held to the rules: only a bound
    const auto fontSize = ctx().fontSizeS();
    const auto lineH = ctx().fontS.MeasureText("Ag", fontSize, FontSpacing).y;
    const auto& me = ctx().myPlayerName;
    const auto myAvatarVersion = ctx().players.contains(ctx().myPlayerId) ? ctx().myPlayer().avatarVersion : 0;
    const auto isGameOn = ctx().isGameStarted;

    // a separator at the end is one that is being typed: the name is without it, as at the sign-up
    const auto& typedName = window.newName.text;
    const auto isSeparatorLast = not std::empty(typedName) and isNameSeparator(typedName.back());
    const auto newName = PlayerNameView{typedName}.substr(0, std::size(typedName) - (isSeparatorLast ? 1 : 0));
    const auto& newPassword = window.newPassword.text;
    const auto canChangeName
        = not isGameOn and not window.isNamePending and isValidPlayerName(newName) and newName != me;
    const auto canChangePassword = not window.isPasswordPending
        and not std::empty(window.currentPassword.text)
        and isValidPassword(newPassword)
        and not isPasswordTheName(me, newPassword)
        and window.confirmation.text == newPassword;
    const auto canRemoveAvatar = not window.isAvatarPending and myAvatarVersion != 0;
    // under each part, what the server said of it or what is wrong with what is typed; a line only when there is one
    const auto avatarHint = LoginHint{window.avatarNotice.text, window.avatarNotice.isError};
    const auto nameHint = std::invoke([&] -> LoginHint {
        const auto& notice = window.nameNotice;
        if (notice.text != GameText::None) { return {notice.text, notice.isError}; }
        if (isGameOn) { return {GameText::FinishTheGameFirst}; }
        if (not std::empty(newName) and not isValidPlayerName(newName)) { return {GameText::NameRules, true}; }
        return {};
    });
    const auto passwordHint = std::invoke([&] -> LoginHint {
        const auto& notice = window.passwordNotice;
        if (notice.text != GameText::None) { return {notice.text, notice.isError}; }
        if (not std::empty(newPassword) and not isValidPassword(newPassword)) {
            return {GameText::PasswordRules, true};
        }
        if (isPasswordTheName(me, newPassword)) { return {GameText::PasswordIsName, true}; }
        if (not std::empty(window.confirmation.text) and window.confirmation.text != newPassword) {
            return {GameText::PasswordsDiffer, true};
        }
        return {};
    });
    const auto hintH = [&](const LoginHint& hint) { return hint.text != GameText::None ? lineH + Gap : 0.f; };
    const auto avatarH = avatarBlockH + hintH(avatarHint);
    const auto nameH = fieldH + Gap + hintH(nameHint) + actionH;
    const auto passwordH = 3.f * (fieldH + Gap) + hintH(passwordHint) + actionH;
    constexpr auto privacyH = layout::ControlH; // the switch of the ladder
    constexpr auto panelOverhead = PanelHeadingH + PanelPad;
    const auto height
        = HeaderH + 5.f * Gap + 4.f * panelOverhead + avatarH + nameH + passwordH + privacyH + actionH + Pad;
    if (not std::exchange(window.isPlaced, true)) {
        // Where the settings are, with room for all three notices to appear without moving the window.
        const auto maxHeight = height + 3.f * (lineH + Gap) - hintH(avatarHint) - hintH(nameHint) - hintH(passwordHint);
        const auto& settings = ctx().settingsMenu.windowBoxPos;
        window.windowBoxPos = r::Vector2{
            settings.x, std::max(layout::TopY, std::min(settings.y, VirtualH - layout::Margin - maxHeight))};
        window.placedPos = window.windowBoxPos;
    }
    window.box = r::Rectangle{window.windowBoxPos.x, window.windowBoxPos.y, window.windowBoxW, height};
    const auto& box = window.box;

    // the keyboard: to the field typed in, unless what it is part of is sent and not answered yet
    const auto isNameField = [](const Field field) { return field == Field::NewName; };
    const auto bufferOf = [&](const Field field) -> TextField& {
        switch (field) {
        case Field::NewName: return window.newName;
        case Field::CurrentPassword: return window.currentPassword;
        case Field::NewPassword: return window.newPassword;
        case Field::Confirmation: break;
        }
        return window.confirmation;
    };
    const auto isEditable = [&](const Field field) {
        return isNameField(field) ? not window.isNamePending : not window.isPasswordPending;
    };
    const auto typed
        = [&](const Field field) { (isNameField(field) ? window.nameNotice : window.passwordNotice) = {}; };
    static constexpr auto fields
        = std::array{Field::NewName, Field::CurrentPassword, Field::NewPassword, Field::Confirmation};
    for (const auto field : fields) {
        if (ctx().keyInputs.pendingTouch.field == &bufferOf(field) and isEditable(field)) {
            window.activeField = field;
        }
    }
    const auto edit = std::invoke([&] -> TextEdit {
        if (not isKeyboard) { return {}; }
        const auto field = window.activeField;
        if (not isEditable(field)) { return {.formKey = takeFormKey()}; }
        // the name as at the sign-up; a current password as it may be (users made with pref-cli), a new one by the
        // rules
        if (field == Field::NewName) { return editTextField(window.newName, false, isSignUpNameCharacter); }
        const auto isCurrent = field == Field::CurrentPassword;
        return editTextField(
            bufferOf(field), true, asciiCharacters(isCurrent ? maxCurrentPassword : MaxPasswordLength));
    });
    if (edit.isChanged) { typed(window.activeField); }
    const auto step = [&](const std::size_t by) {
        const auto next = (static_cast<std::size_t>(std::to_underlying(window.activeField)) + by) % std::size(fields);
        window.activeField = fields[next];
    };
    if (edit.formKey == KeyInput::Kind::Up or edit.formKey == KeyInput::Kind::ShiftTab) {
        step(std::size(fields) - 1);
    } else if (edit.formKey == KeyInput::Kind::Down or edit.formKey == KeyInput::Kind::Tab) {
        step(1);
    } else if (edit.formKey == KeyInput::Kind::Enter and not canChangePassword) {
        if (window.activeField == Field::CurrentPassword and not std::empty(window.currentPassword.text)) {
            window.activeField = Field::NewPassword;
        } else if (
            window.activeField == Field::NewPassword
            and isValidPassword(newPassword)
            and not isPasswordTheName(me, newPassword)) {
            window.activeField = Field::Confirmation;
        }
    }

    const auto palette = currentPalette();
    const auto close = window.isPending() ? CloseButton::Disabled : CloseButton::Enabled;
    if (drawChrome(WindowId::Profile, box, GameText::ProfileTitle, ProfileIcon, close, &palette)) {
        window.hide();
        return;
    }
    // back to the settings, in place of the badge, as the close button is: not while something is unanswered
    if (drawBackButton(WindowId::Profile, box, not window.isPending())) {
        auto& settings = ctx().settingsMenu;
        // moved: the settings come back where it is
        if (window.windowBoxPos != window.placedPos) { settings.windowBoxPos = window.windowBoxPos; }
        window.hide();
        settings.isVisible = true;
        return;
    }
    const auto mousePos = r::Mouse::GetPosition();
    const auto isClicked = [&](const r::Rectangle& rect) {
        return isMouse and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON) and mousePos.CheckCollision(rect);
    };
    const auto drawHint = [&](const r::Rectangle& panel, const float y, const LoginHint hint) {
        drawLoginHint({panel.x, y, panel.width, lineH}, hint);
    };
    const auto drawField = [&](const r::Rectangle& rect, const Field field, const GameText placeholder) {
        if (isClicked(rect)) { window.activeField = field; }
        const auto isSecret = field != Field::NewName and not window.isPasswordShown;
        const auto isCurrent = field == Field::CurrentPassword;
        const auto enterKey = std::invoke([&] {
            if (field == Field::NewName or field == Field::Confirmation or canChangePassword) {
                return EnterKeyKind::Done;
            }
            return EnterKeyKind::Next;
        });
        const auto meta = TextFieldMeta{
            .window = WindowId::Profile,
            .kind = isNameField(field) ? TextFieldKind::Identifier : TextFieldKind::Password,
            .enterKey = enterKey,
            .maxLength = isNameField(field) ? MaxPlayerNameLength
                : isCurrent                 ? maxCurrentPassword
                                            : MaxPasswordLength,
            .isEditable = isEditable(field)};
        drawInputField(
            rect,
            bufferOf(field),
            isSecret,
            isKeyboard and window.activeField == field and isEditable(field),
            placeholder,
            meta);
    };
    const auto drawButton = [&](const r::Rectangle& rect, const GameText text, const bool isEnabled) {
        return withGuiFont(ctx().fontS, [&] {
            const auto label = ctx().localizeText(text);
            return withGuiState(
                       STATE_DISABLED, not isEnabled, [&] { return drawRoundedButtonInput(rect, label.c_str()); })
                and isEnabled;
        });
    };
    const auto panelW = box.width - 2.f * Pad;
    const auto panelX = box.x + Pad;
    auto panelY = box.y + HeaderH + Gap;
    const auto nextPanel = [&](const GameText heading, const float contentH) {
        const auto panelH = panelOverhead + contentH;
        const auto content = drawPanel({panelX, panelY, panelW, panelH}, heading, palette);
        panelY += panelH + Gap;
        return content;
    };

    // Identity: an avatar preview with the copied ID and avatar actions beside it.
    const auto avatar = nextPanel(GameText::AvatarSection, avatarH);
    const auto preview = r::Rectangle{avatar.x, avatar.y + (avatarBlockH - avatarS) * 0.5f, avatarS, avatarS};
    const auto avatarButtonX = preview.x + avatarS + Gap;
    const auto avatarButtonW = avatar.x + avatar.width - avatarButtonX;
    const auto shortId = ctx().myPlayerId.substr(0, ShortPlayerIdLength);
    const auto playerIdLabel = fmt::format("{} {}", ctx().localizeText(GameText::PlayerIdLabel), shortId);
    const auto playerIdButton = r::Rectangle{avatarButtonX, avatar.y, avatarButtonW, avatarActionH};
    if (withGuiFont(
            ctx().fontS, [&] { return drawRoundedButton(playerIdButton, playerIdLabel.c_str(), UiSound::Press); })) {
        copyPlayerId(shortId);
    }
    if (isMouse and mousePos.CheckCollision(playerIdButton)) {
        ctx().tooltip = ctx().localizeText(GameText::CopyPlayerId);
    }
    if (const auto* texture = avatarOf(ctx().myPlayerId, myAvatarVersion)) {
        drawAvatar(*texture, preview);
    } else {
        const auto center = r::Vector2{preview.x + avatarS * 0.5f, preview.y + avatarS * 0.5f};
        smooth::fillCircle(center, avatarS * 0.5f, getGuiColor(TEXTBOX, BASE_COLOR_NORMAL));
        smooth::ring(center, avatarS * 0.5f - 1.f, avatarS * 0.5f, getGuiColor(TEXTBOX, BORDER_COLOR_NORMAL));
        const auto letter = std::string{
            std::empty(me) ? std::string_view{"?"} : std::string_view{me}.substr(0, nextCharacter(me, 0uz))};
        const auto letterSize = ctx().fontL.MeasureText(letter, ctx().fontSizeL() * 0.8f, FontSpacing);
        ctx().fontL.DrawText(
            letter,
            {center.x - letterSize.x * 0.5f, center.y - letterSize.y * 0.5f},
            ctx().fontSizeL() * 0.8f,
            FontSpacing,
            getGuiColor(TEXTBOX, TEXT_COLOR_NORMAL));
    }
    constexpr auto avatarActionStep = avatarActionH + avatarActionGap;
    const auto uploadButton = r::Rectangle{avatarButtonX, avatar.y + avatarActionStep, avatarButtonW, avatarActionH};
    const auto removeButton
        = r::Rectangle{avatarButtonX, avatar.y + 2.f * avatarActionStep, avatarButtonW, avatarActionH};
    if (drawButton(uploadButton, GameText::UploadButton, not window.isAvatarPending)) {
        playSound(UiSound::Open);
        window.avatarNotice = {};
        chooseAvatarFile();
    }
    if (drawButton(removeButton, GameText::RemoveButton, canRemoveAvatar)) {
        playSound(UiSound::Cancel);
        if (sendSetAvatar({})) {
            window.isAvatarPending = true;
            window.avatarNotice = {};
        }
    }
    drawHint(avatar, avatar.y + avatarBlockH + Gap, avatarHint);

    // the name: the one the player logs in with too
    const auto name = nextPanel(GameText::PlayerName, nameH);
    drawField({name.x, name.y, name.width, fieldH}, Field::NewName, GameText::NewName);
    const auto nameHintY = name.y + fieldH + Gap;
    drawHint(name, nameHintY, nameHint);
    const auto isChangeNameClicked = drawButton(
        {name.x, nameHintY + hintH(nameHint), name.width, actionH}, GameText::ChangeNameButton, canChangeName);

    // the password: the current one, the new one twice
    const auto password = nextPanel(GameText::Password, passwordH);
    auto y = password.y;
    const auto currentRect = r::Rectangle{password.x, y, password.width - eyeGap - fieldH, fieldH};
    drawField(currentRect, Field::CurrentPassword, GameText::CurrentPassword);
    const auto eye = r::Rectangle{currentRect.x + currentRect.width + eyeGap, y, fieldH, fieldH};
    drawPasswordToggle(WindowId::Profile, eye, window.isPasswordShown);
    y += fieldH + Gap;
    drawField({password.x, y, password.width, fieldH}, Field::NewPassword, GameText::NewPassword);
    y += fieldH + Gap;
    drawField({password.x, y, password.width, fieldH}, Field::Confirmation, GameText::ConfirmNewPassword);
    y += fieldH + Gap;
    drawHint(password, y, passwordHint);
    y += hintH(passwordHint);
    const auto isChangePasswordClicked
        = drawButton({password.x, y, password.width, actionH}, GameText::ChangePasswordButton, canChangePassword);

    // whether the others see the player in the ladder: switched once the server has said what it is, and sent at once
    const auto privacy = nextPanel(GameText::PrivacySection, privacyH);
    auto isShownInLadder = window.isShownInLadder.value_or(true);
    const auto canSwitchLadder = window.isShownInLadder.has_value() and not window.isLadderPending;
    if (drawSwitch(
            WindowId::Profile,
            {privacy.x, privacy.y, privacy.width, privacyH},
            GameText::ShowMeInLadder,
            isShownInLadder,
            canSwitchLadder)
        and sendSetLadderVisibility(not isShownInLadder)) {
        window.isLadderPending = true;
        window.isShownInLadder = isShownInLadder;
    }

    const auto isDeleteClicked = [&] {
        const auto rect = r::Rectangle{panelX, panelY, panelW, actionH};
        const auto draw = [&] { return drawButton(rect, GameText::DeleteAccountButton, not isGameOn); };
        const auto state = guiButtonState(rect);
        if (isGameOn or state == STATE_DISABLED) { return draw(); }
        const auto offset = 3 * static_cast<int>(state);
        const auto isHeld = state == STATE_PRESSED;
        const auto fill = actionButtonFill(redColor(), state == STATE_FOCUSED or isHeld, isHeld);
        const auto level = luminance(fill);
        const auto label = contrast(1.f, level) > contrast(0.f, level) ? WHITE : BLACK;
        return withGuiStyles(
            BUTTON,
            {{BASE_COLOR_NORMAL + offset, ColorToInt(fill)},
             {BORDER_COLOR_NORMAL + offset, ColorToInt(actionButtonBorder(fill))},
             {TEXT_COLOR_NORMAL + offset, ColorToInt(label)}},
            draw);
    }();
    if (isDeleteClicked) {
        playSound(UiSound::Open);
        if (ctx().deleteAccountWindow.isVisible) {
            raiseWindow(WindowId::DeleteAccount);
        } else {
            ctx().deleteAccountWindow.show();
        }
    }

    const auto isEnter = edit.formKey == KeyInput::Kind::Enter;
    if (canChangeName and (isChangeNameClicked or (isEnter and isNameField(window.activeField)))) {
        playSound(UiSound::Confirm);
        if (sendChangeName(newName)) {
            window.isNamePending = true;
            window.nameNotice = {};
        } else {
            window.nameNotice = {GameText::ProfileNotChanged, true};
        }
    }
    if (canChangePassword and (isChangePasswordClicked or (isEnter and not isNameField(window.activeField)))) {
        playSound(UiSound::Confirm);
        if (sendChangePassword(window.currentPassword.text, newPassword)) {
            window.isPasswordPending = true;
            window.passwordNotice = {};
        } else {
            window.passwordNotice = {GameText::ProfileNotChanged, true};
        }
    }
}

// Who has lost on time or left the game, to everyone at the table: what it costs them in a match (nothing in a party),
// and that the game ends with the deals played so far. OK under it; Enter and Escape close it too.
auto drawGameOverWindow() -> void
{
    auto& window = ctx().gameOverWindow;
    if (hasKeyboard(WindowId::GameOver) and withClickSound(r::Keyboard::IsKeyPressed(KEY_ENTER), UiSound::Confirm)) {
        window.isVisible = false;
    }
    if (not window.isVisible or not ctx().isLoggedIn) { return; }
    static constexpr auto pad = layout::Pad;
    static constexpr auto rowH = layout::ControlH;
    static constexpr auto width = layout::DialogW;
    // A match punishes the one who ran out or left, who is told so; a party of friends doesn't. Each one is told who
    // ran out or left: "you" to that one, their name to the others.
    const auto isAbandoned = window.reason == GameOverWindow::Reason::Abandoned;
    const auto icon = isAbandoned ? AbandonGameIcon : HourglassEndIcon;
    const auto hasPenalty = window.penalty > 0;
    const auto isMe = window.playerId == ctx().myPlayerId;
    // the change of MMR in a match is the viewer's own penalty
    const auto isMine = isMe and (hasPenalty or isAbandoned);
    const auto& font = ctx().fontS;
    const auto fontSize = ctx().fontSizeS();
    const auto lineH = roundedWindowUi::messageLineHeight();
    const auto textW = width - pad * 2.f;
    // Who ran out or left, and how the game ends: with the deals played, and in a match with what it changes on top of
    // them, which ends the text after what says it: the penalty, red, to the one who pays it; to each of
    // the others their share of it, green (the game stays zero-sum), so that nothing after it reads as the whole
    // result. The name, wherever it is, in yellow: it is what matters.
    const auto color = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    const auto hasBonus = not isMine and window.bonus > 0;
    const auto change = isMine or not hasBonus ? -window.penalty : window.bonus;
    const auto changeColor = isMine ? redColor() : hasBonus ? greenColor() : color;
    const auto leadFormat = std::invoke([&] {
        if (isAbandoned) { return isMe ? GameText::YouAbandonedTheGame : GameText::PlayerAbandonedTheGame; }
        if (hasPenalty) { return isMe ? GameText::YouLostOnTime : GameText::PlayerLostOnTime; }
        return isMe ? GameText::YourTimeRanOut : GameText::PlayerTimeRanOut;
    });
    const auto endFormat = std::invoke([&] {
        if (not hasPenalty) { return GameText::GameEndsWithCurrentResults; }
        return isMine or hasBonus ? GameText::MmrAfterDealsForMe : GameText::PenaltyAfterDealsForPlayer;
    });
    const auto wrap = [&](const GameText text, const ColoredLine& tail = {}) {
        return wrapWithName(
            font, fontSize, ctx().localizeText(text), window.playerName, color, yellowColor(), textW, tail);
    };
    const auto leadLines = wrap(leadFormat);
    const auto endLines = hasPenalty ? wrap(endFormat, mmrChangeRuns(change, changeColor, color)) : wrap(endFormat);
    const auto lines
        = [&](const std::vector<ColoredLine>& part) { return lineH * static_cast<float>(std::size(part)); };
    const auto height = roundedWindowUi::HeaderH + pad * 2.f + lines(leadLines) + lines(endLines) + layout::Gap + rowH;
    // At the table it stands over the upper part of the score sheet, clear of the final results around its middle:
    // centered a quarter of the sheet down. In the lobby where its pop-ups are.
    const auto sheet = scoreSheetRect();
    const auto pos = ctx().isGameStarted
        ? r::Vector2{sheet.x + (sheet.width - width) * 0.5f, sheet.y + sheet.height * 0.25f - height * 0.5f}
        : dialogPos(width, height);
    window.rect = r::Rectangle{pos, r::Vector2{width, height}};
    // the title is the same for everyone at the table, the icon tells why the game is over
    const auto title = GameText::GameOver;
    if (roundedWindowUi::drawChrome(WindowId::GameOver, window.rect, title, icon)) {
        window.isVisible = false;
        return;
    }
    auto y = window.rect.y + roundedWindowUi::HeaderH + pad;
    y = drawCenteredLines(font, fontSize, leadLines, window.rect, y, lineH);
    y = drawCenteredLines(font, fontSize, endLines, window.rect, y, lineH) + layout::Gap;
    static constexpr auto buttonW = layout::ButtonW;
    const auto okButton = r::Rectangle{window.rect.x + (width - buttonW) * 0.5f, y, buttonW, rowH};
    const auto isOk = withGuiFont(ctx().fontS, [&] {
        const auto okText = ctx().localizeText(GameText::Ok);
        return drawRoundedButton(okButton, okText.c_str(), UiSound::Confirm);
    });
    if (isOk) { window.isVisible = false; }
}

// Lay out the message once, including when a new message replaces one still on screen.
auto AnnouncementWindow::setText(const std::string_view text) -> void
{
    message = layOutMarkdown(text, layout::WideW - 2.f * layout::Pad);
    view = {};
}

// The announcement, or the message, of the administrators. Keep OK in sight even when the text needs scrolling.
auto drawAnnouncementWindow() -> void
{
    auto& window = ctx().announcementWindow;
    if (not window.isVisible()) { return; }
    // an announcement ends with the session, a notice of the login with the login
    if (not window.isShownNow(ctx().isLoggedIn)
        or (window.visibleUntil > 0.0 and ctx().window.GetTime() >= window.visibleUntil)) {
        window.clear();
        return;
    }
    // Enter is OK, Escape closes it as well (see `windowTable`)
    if (hasKeyboard(WindowId::Announcement)
        and withClickSound(r::Keyboard::IsKeyPressed(KEY_ENTER), UiSound::Confirm)) {
        dismissAnnouncement();
        return;
    }
    static constexpr auto pad = layout::Pad;
    static constexpr auto rowH = layout::ControlH;
    const auto isWarning = window.kind == AnnouncementKind::ANNOUNCEMENT_WARNING;
    const auto title = ctx().localizeText(
        window.title != GameText::None                              ? window.title
            : isWarning                                             ? GameText::AdminWarningTitle
            : window.kind == AnnouncementKind::ANNOUNCEMENT_MESSAGE ? GameText::AdminMessageTitle
                                                                    : GameText::AnnouncementTitle);
    const auto icon = window.title == GameText::MaintenanceTitle ? MaintenanceIcon
        : isWarning                                              ? WarningIcon
                                                                 : AnnouncementIcon;
    // Leave the login form clear. In a session a tall message can use the space between both toolbars.
    static constexpr auto loginTop = (VirtualH - LoginWindowHeight) * 0.5f - LoginWindowShiftY;
    const auto maxH = window.isLoginNotice ? loginTop - layout::Gap - layout::Margin : layout::BottomY - layout::TopY;
    const auto& message = window.message;
    const auto fullH = roundedWindowUi::HeaderH + 3.f * pad + std::max(rowH, std::ceil(message.height)) + rowH;
    const auto height = std::min(fullH, maxH);
    // Fit a single line and its localized title. For longer messages add room for a scroll bar only if needed.
    const auto scrolls = fullH > maxH;
    const auto width = message.lines.size() == 1
        ? std::max({layout::DialogW, roundedWindowUi::titleWidth(title), message.lines.front().width + pad * 2.f})
        : layout::WideW + (scrolls ? TextBarSpace : 0.f);
    const auto y = window.isLoginNotice ? loginTop - layout::Gap - height
                                        : std::min(dialogPos(width, height).y, layout::BottomY - height);
    window.rect = r::Rectangle{(VirtualW - width) * 0.5f, y, width, height};
    if (roundedWindowUi::drawChrome(WindowId::Announcement, window.rect, title, icon)) {
        dismissAnnouncement();
        return;
    }
    const auto wasDragged = drawMarkdown(
        WindowId::Announcement,
        window.rect,
        roundedWindowUi::messageArea(window.rect),
        {0.f, scrolls ? pad : 0.f},
        message,
        window.view,
        isWarning);
    static constexpr auto buttonW = layout::ButtonW;
    const auto okButton
        = r::Rectangle{window.rect.x + (width - buttonW) * 0.5f, y + height - pad - rowH, buttonW, rowH};
    const auto isOk = withGuiFont(ctx().fontS, [&] {
        const auto okText = ctx().localizeText(GameText::Ok);
        return drawRoundedButton(okButton, okText.c_str(), UiSound::Confirm);
    });
    if (isOk and not wasDragged) { dismissAnnouncement(); }
}

auto drawTalonDiscardPopUp() -> void
{
    auto& popUp = ctx().talonDiscardPopUp;
    if (not popUp.isVisible) { return; }
    const auto message
        = ctx().localizeText(popUp.isDownThreeTricks ? GameText::GoDownThreeTricks : GameText::DiscardSelectedCards);
    const auto yes = ctx().localizeText(GameText::Yes);
    const auto no = ctx().localizeText(GameText::No);
    const auto clicked = withGuiFont(ctx().fontS, [&] {
        // The message-box layout, with independent control of the two buttons.
        constexpr auto pad = layout::Pad;
        constexpr auto buttonH = layout::ControlH;
        const auto box = talonDiscardPopUpRect();
        if (roundedWindowUi::drawChrome(WindowId::TalonDiscard, box, GameText::ConfirmTitle, ConfirmIcon)) { return 0; }
        roundedWindowUi::drawMessageLabel(roundedWindowUi::messageArea(box), message);
        auto button = r::Rectangle{
            box.x + pad, box.y + box.height - buttonH - pad, (box.width - 2.f * pad - layout::Gap) * 0.5f, buttonH};
        return withGuiStyle(BUTTON, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER, [&] {
            // The discard animation plays the sound, even when it waits for DealFinished.
            const auto confirmed = withGuiState(STATE_DISABLED, gameActionReleaseBlocked(), [&] {
                return drawRoundedButtonInput(button, yes.c_str());
            });
            button.x += button.width + layout::Gap;
            const auto canceled = drawRoundedButton(button, no.c_str(), UiSound::Cancel);
            return confirmed ? PREF_OK_CLICK : canceled ? 0 : PREF_NO_CLICK;
        });
    });
    if (clicked == PREF_NO_CLICK) { return; }
    if (clicked == PREF_OK_CLICK) {
        if (popUp.isDownThreeTricks) {
            // Only DealFinished confirms this action. A pause can reject it without touching the hand or bid.
            if (sendDiscardTalon(PREF_PASS)) {
                ctx().gameInput.downThree
                    = isChoosingContractAfterDiscard() ? std::vector<CardNameView>{} : ctx().discardedTalon;
            }
            return;
        }
        startMyTalonDiscardAnimation(ctx().discardedTalon);
        removeCardsFromHand(ctx().myPlayer(), ctx().discardedTalon);
        if (const auto isSixSpade = ctx().bidding.rank == 0; isSixSpade) {
            ctx().bidding.rank = AllRanks;
        } else if (const auto isNotAllPassed = ctx().bidding.rank != AllRanks; isNotAllPassed) {
            --ctx().bidding.rank;
        }
        ctx().bidding.isVisible = true;
        clearDecisionOdds();
        sendRequestDecisionOdds();
    } else {
        if (not popUp.isDownThreeTricks) { ctx().discardedTalon.clear(); }
    }
    popUp.isVisible = false;
    popUp.isDownThreeTricks = false;
}

// A pill with the league of the latest finished season the player was ranked in, next to a name: its emblem, and a
// crown with the number of the seasons they won (the crown alone for a champion of the latest one).
// The badges are shown in the lobby and in the ladder, but not at the table during the play.
struct LeagueBadge {
    League league = LEAGUE_NONE; // none: no badge
    std::string_view icon; // of the league
    std::string_view crown; // of the titles of the other seasons
    std::string count; // "×2"
    const ::Font* iconFont{};
    float fontSize{};
    float iconW{};
    float crownW{};
    float countW{};
    float gap{};
    r::Vector2 size{}; // whole pixels
};

inline constexpr auto BadgePillMargin = 1; // transparent pixels around the pill in its texture

[[nodiscard]] auto leagueIcon(const League league) -> std::string_view
{
    if (league == LEAGUE_DIAMOND) { return DiamondLeagueIcon; }
    if (league == LEAGUE_CHAMPION) { return ChampionIcon; }
    return LeagueIcon;
}

// The champion uses the yellow of the scheme. The other metals need darker ink on Bluish.
[[nodiscard]] auto leagueColor(const League league) -> r::Color
{
    // by the value of the league, from BRONZE to DIAMOND
    static constexpr auto colors = std::array<::Color, 5>{
        {{205, 127, 50, 255}, {165, 175, 190, 255}, {240, 190, 20, 255}, {38, 190, 180, 255}, {110, 160, 255, 255}}};
    static constexpr auto darkColors = std::array<::Color, 5>{
        {{143, 73, 33, 255}, {87, 105, 127, 255}, {126, 99, 0, 255}, {0, 111, 105, 255}, {43, 90, 163, 255}}};
    if (league >= LEAGUE_BRONZE and league <= LEAGUE_DIAMOND) {
        const auto i = static_cast<std::size_t>(league - LEAGUE_BRONZE);
        const auto isLight = ctx().settingsMenu.loadedColorScheme == "bluish";
        return isLight ? darkColors[i] : colors[i];
    }
    return yellowColor();
}

[[nodiscard]] auto leagueText(const League league) -> std::string
{
    // by the value of the league, from BRONZE to CHAMPION
    static constexpr auto texts = std::array{
        GameText::LeagueBronze,
        GameText::LeagueSilver,
        GameText::LeagueGold,
        GameText::LeaguePlatinum,
        GameText::LeagueDiamond,
        GameText::LeagueChampion};
    if (league < LEAGUE_BRONZE or league > LEAGUE_CHAMPION) { return {}; }
    return ctx().localizeText(texts[static_cast<std::size_t>(league - LEAGUE_BRONZE)]);
}

// The emblems are of a font of their own, of the size they are drawn in next to the names of that font
[[nodiscard]] auto leagueIconFont(const float nameFontSize) -> const ::Font&
{ return nameFontSize <= ctx().fontSizeS() + 0.5f ? ctx().fontLeagueS : ctx().fontLeagueM; }

// NOTE: the font is the C struct on purpose: a temporary `r::Font` made of `GuiGetFont()` would unload the font
[[nodiscard]] auto makeLeagueBadge(
    const ::Font& font, const float nameFontSize, const League league, const std::int32_t titles = 0) -> LeagueBadge
{
    if (league == LEAGUE_NONE) { return {}; }
    const auto& iconFont = leagueIconFont(nameFontSize);
    auto result = LeagueBadge{};
    result.league = league;
    result.icon = leagueIcon(league);
    result.iconFont = &iconFont;
    if (league != LEAGUE_CHAMPION and titles > 0) { result.crown = ChampionIcon; }
    if (titles > 1) { result.count = fmt::format("×{}", titles); }
    result.fontSize = nameFontSize * 0.8f;
    const auto iconSize = fontSize(iconFont);
    const auto measureIcon = [&](const std::string_view icon) {
        return std::empty(icon) ? 0.f : MeasureTextEx(iconFont, std::string{icon}.c_str(), iconSize, FontSpacing).x;
    };
    result.iconW = measureIcon(result.icon);
    result.crownW = measureIcon(result.crown);
    result.countW
        = std::empty(result.count) ? 0.f : MeasureTextEx(font, result.count.c_str(), result.fontSize, FontSpacing).x;
    result.gap = result.fontSize * 0.2f;
    const auto contentW = result.iconW
        + (std::empty(result.crown) ? 0.f : result.gap + result.crownW)
        + (std::empty(result.count) ? 0.f : result.gap * 0.5f + result.countW);
    const auto height = std::round(result.fontSize * 1.3f);
    result.size = r::Vector2{std::max(height, std::round(contentW + result.fontSize * 0.8f)), height};
    return result;
}

[[nodiscard]] auto makeLeagueBadge(const ::Font& font, const float nameFontSize, const SeasonAwards& awards)
    -> LeagueBadge
{ return makeLeagueBadge(font, nameFontSize, latestLeague(awards), championTitles(awards)); }

// The room a badge takes after a name, nothing without a league
[[nodiscard]] auto leagueBadgeRoom(const LeagueBadge& badge, const float gap) -> float
{ return badge.league == LEAGUE_NONE ? 0.f : gap + badge.size.x; }

// A smooth pill of the given size and colors. The shapes are drawn without anti-aliasing, which shows on a shape
// this small, so the pill is rasterized here, with the coverage of its edge computed per pixel, once per look.
[[nodiscard]] auto badgePillTexture(
    const int width, const int height, const r::Color rimColor, const r::Color fillColor) -> const r::Texture&
{
    auto& textures = ctx().badgeTextures;
    const auto key = std::tuple{width, height, ColorToInt(rimColor), ColorToInt(fillColor)};
    if (const auto it = textures.find(key); it != std::end(textures)) { return it->second; }
    const auto mix = [](const unsigned char from, const unsigned char to, const float amount) {
        return static_cast<unsigned char>(std::lerp(static_cast<float>(from), static_cast<float>(to), amount));
    };
    const auto radius = static_cast<float>(height) * 0.5f;
    const auto rimWidth = std::max(1.5f, static_cast<float>(height) / 20.f);
    auto image = r::Image{width + BadgePillMargin * 2, height + BadgePillMargin * 2, BLANK};
    for (auto y = 0; y < image.height; ++y) {
        for (auto x = 0; x < image.width; ++x) {
            // The distance from the center of the pixel to the edge of the pill, negative inside the pill
            const auto px = static_cast<float>(x - BadgePillMargin) + 0.5f;
            const auto py = static_cast<float>(y - BadgePillMargin) + 0.5f;
            const auto axisX = std::clamp(px, radius, static_cast<float>(width) - radius);
            const auto distance = std::hypot(px - axisX, py - radius) - radius;
            const auto coverage = std::clamp(0.5f - distance, 0.f, 1.f);
            const auto rim = std::clamp(0.5f + distance + rimWidth, 0.f, 1.f);
            image.DrawPixel(
                x,
                y,
                {mix(fillColor.r, rimColor.r, rim),
                 mix(fillColor.g, rimColor.g, rim),
                 mix(fillColor.b, rimColor.b, rim),
                 static_cast<unsigned char>(coverage * 255.f)});
        }
    }
    auto texture = r::Texture{image.LoadTexture()};
    texture.SetFilter(TEXTURE_FILTER_BILINEAR);
    return textures.emplace(key, std::move(texture)).first->second;
}

// The rim and the emblem are of the color of the league, the crown and the number of the titles of the champion's,
// on the background color. Returns the rectangle of the pill, which is empty without a league.
auto drawLeagueBadge(const ::Font& font, const LeagueBadge& badge, const float left, const float centerY)
    -> r::Rectangle
{
    if (badge.league == LEAGUE_NONE) { return {}; }
    const auto color = leagueColor(badge.league);
    const auto titleColor = leagueColor(LEAGUE_CHAMPION);
    const auto fillColor = getGuiColor(BACKGROUND_COLOR);
    // Whole pixels: the texture is drawn one to one, its edge is smooth already
    const auto pos = r::Vector2{std::round(left), std::round(centerY - badge.size.y * 0.5f)};
    badgePillTexture(static_cast<int>(badge.size.x), static_cast<int>(badge.size.y), color, fillColor)
        .Draw(pos - static_cast<float>(BadgePillMargin));
    const auto contentW = badge.iconW
        + (std::empty(badge.crown) ? 0.f : badge.gap + badge.crownW)
        + (std::empty(badge.count) ? 0.f : badge.gap * 0.5f + badge.countW);
    auto x = std::round(pos.x + (badge.size.x - contentW) * 0.5f);
    const auto iconSize = fontSize(*badge.iconFont);
    const auto drawIcon = [&](const std::string_view icon, const float width, const r::Color iconColor) {
        const auto y = std::round(centerY - iconSize * 0.5f);
        ::DrawTextEx(*badge.iconFont, std::string{icon}.c_str(), {x, y}, iconSize, FontSpacing, iconColor);
        x += width;
    };
    drawIcon(badge.icon, badge.iconW, color);
    if (not std::empty(badge.crown)) {
        x += badge.gap;
        drawIcon(badge.crown, badge.crownW, titleColor);
    }
    if (not std::empty(badge.count)) {
        x += badge.gap * 0.5f;
        const auto textH = MeasureTextEx(font, badge.count.c_str(), badge.fontSize, FontSpacing).y;
        ::DrawTextEx(font, badge.count.c_str(), {x, centerY - textH * 0.5f}, badge.fontSize, FontSpacing, titleColor);
    }
    return {pos, badge.size};
}

struct BotSeatBadge {
    std::string text;
    float fontSize{};
    r::Vector2 textSize;
    r::Vector2 size;
};

[[nodiscard]] auto makeBotSeatBadge(const ::Font& font, const float nameFontSize) -> BotSeatBadge
{
    const auto size = nameFontSize * 0.8f;
    auto text = ctx().localizeText(GameText::BotBadge);
    const auto textSize = r::Vector2{MeasureTextEx(font, text.c_str(), size, FontSpacing)};
    const auto height = std::round(size * 1.3f);
    return {std::move(text), size, textSize, {std::max(height, std::round(textSize.x + size * 0.8f)), height}};
}

auto drawBotSeatBadge(const ::Font& font, const BotSeatBadge& badge, const float left, const float centerY) -> void
{
    const auto fill = getGuiColor(BACKGROUND_COLOR);
    const auto pos = r::Vector2{std::round(left), std::round(centerY - badge.size.y * 0.5f)};
    badgePillTexture(static_cast<int>(badge.size.x), static_cast<int>(badge.size.y), mutedTextColor(LABEL), fill)
        .Draw(pos - static_cast<float>(BadgePillMargin));
    ::DrawTextEx(
        font,
        badge.text.c_str(),
        {pos.x + (badge.size.x - badge.textSize.x) * 0.5f, centerY - badge.textSize.y * 0.5f},
        badge.fontSize,
        FontSpacing,
        getGuiColor(LABEL, TEXT_COLOR_NORMAL));
}

// The seasons the player was ranked in, a line for each: "Season 3: Gold, 12 of 340"
[[nodiscard]] auto formatAwards(const SeasonAwards& awards) -> std::string
{
    const auto lines = awards.awards()
        | rv::transform([](const SeasonAward& award) {
                           return fmt::format(
                               fmt::runtime(ctx().localizeText(GameText::SeasonLeague)),
                               award.season(),
                               leagueText(award.league()),
                               award.place(),
                               award.ranked());
                       })
        | rng::to_vector;
    return fmt::format("{}", fmt::join(lines, "\n"));
}

// Keep the season results above a guide to all the leagues, from Bronze to Champion.
auto drawAwardsTooltip(const TooltipRequest& tooltip, const r::Vector2& mousePos) -> void
{
    static constexpr auto cellPadX = 10.f;
    static constexpr auto cellPadY = 7.f;
    static constexpr auto cellGap = 6.f;
    static constexpr auto labelGap = 6.f;
    static constexpr auto dividerGap = 10.f;
    static constexpr auto dividerH = 2.f;
    const auto& font = ctx().fontS;
    const auto size = ctx().fontSizeS();
    const auto ink = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    const auto historySize = font.MeasureText(tooltip.text, size, FontSpacing);

    struct Entry {
        LeagueBadge badge;
        std::string label;
        r::Vector2 labelSize;
    };
    auto entries = std::array<Entry, LEAGUE_CHAMPION - LEAGUE_BRONZE + 1>{};
    auto cellW = 0.f;
    auto badgeH = 0.f;
    auto labelH = 0.f;
    for (auto&& [i, entry] : entries | rv::enumerate) {
        const auto league = static_cast<League>(LEAGUE_BRONZE + i);
        entry.badge = makeLeagueBadge(font, ctx().fontSizeM(), league);
        entry.label = leagueText(league);
        entry.labelSize = font.MeasureText(entry.label, size, FontSpacing);
        cellW = std::max(cellW, std::max(entry.badge.size.x, entry.labelSize.x) + cellPadX * 2.f);
        badgeH = std::max(badgeH, entry.badge.size.y);
        labelH = std::max(labelH, entry.labelSize.y);
    }
    const auto cellH = cellPadY * 2.f + badgeH + labelGap + labelH;
    const auto guideW = (cellW + cellGap) * static_cast<float>(std::size(entries)) - cellGap;
    const auto contentW = std::max(historySize.x, guideW);
    const auto guideOffset = historySize.y + dividerGap * 2.f + dividerH;
    const auto pos = drawTooltipSurface({contentW, guideOffset + cellH}, mousePos);
    font.DrawText(tooltip.text, pos, size, FontSpacing, ink);
    r::Rectangle{pos.x, pos.y + historySize.y + dividerGap, contentW, dividerH}.Draw(Fade(ink, 0.24f));

    const auto y = pos.y + guideOffset;
    auto x = pos.x + (contentW - guideW) * 0.5f;
    for (const auto& entry : entries) {
        if (entry.badge.league == tooltip.league) {
            roundedWindowUi::surface({x, y, cellW, cellH}, 8.f, Fade(ink, 0.12f), Fade(ink, 0.65f), 2.f);
        }
        const auto centerX = x + cellW * 0.5f;
        drawLeagueBadge(font, entry.badge, centerX - entry.badge.size.x * 0.5f, y + cellPadY + badgeH * 0.5f);
        font.DrawText(
            entry.label,
            {centerX - entry.labelSize.x * 0.5f, y + cellPadY + badgeH + labelGap},
            size,
            FontSpacing,
            ink);
        x += cellW + cellGap;
    }
}

auto showAwardsTooltip(const r::Rectangle& badgeRect, const SeasonAwards& awards, const League league) -> void
{
    if (not hasArea(badgeRect) or not r::Mouse::GetPosition().CheckCollision(badgeRect)) { return; }
    ctx().tooltip = TooltipRequest{.text = formatAwards(awards), .league = league};
}

// The friends panel, at the right of the lobby (drawFriendsPanel)
inline constexpr auto FriendsPanelW = layout::DialogW; // as the settings, in the same column

inline constexpr auto ConnectionBadgeBorder = 1.5f;
inline constexpr auto ConnectionBadgePadX = 8.f;

[[nodiscard]] auto connectionBadgeText(const Player& player) -> std::string
{
    if (not player.reconnectDeadline) { return ctx().localizeText(GameText::Connecting); }
    const auto left
        = static_cast<std::uint32_t>(std::ceil(std::max(0.0, *player.reconnectDeadline - reconnectClock())));
    return fmt::format(fmt::runtime(ctx().localizeText(GameText::ConnectingCountdown)), left / 60, left % 60);
}

[[nodiscard]] auto textColorOn(r::Color fill) -> r::Color;

[[nodiscard]] auto connectionBadgePaint() -> roundedWindowUi::ControlPaint
{
    const auto amber = yellowColor();
    const auto ink = textColorOn(amber);
    const auto isHeld = ctx().gamePause.reconnectHeldAt.has_value();
    return {
        .fill = isHeld ? r::Color{Fade(amber, 0.55f)} : amber,
        .border = getGuiColor(BACKGROUND_COLOR),
        .text = isHeld ? r::Color{Fade(ink, 0.7f)} : ink,
    };
}

// The status is centered on the seat's X when it fits and kept within the given edges: a yellow pill with dark text (or
// light, on the dark yellow of a light scheme), as the time of a turn that runs out, parted from what is under it by a
// rim of the background. While the countdown is held (by a pause), it is dimmed as the clock is (clockLook).
auto drawConnectionBadge(
    const std::string& text, const r::Vector2 top, const float left, const float right, const float padY = 4.f) -> void
{
    const auto& font = ctx().fontS;
    const auto size = ctx().fontSizeS();
    const auto natural = font.MeasureText(text, size, FontSpacing);
    const auto scale = std::min(1.f, (right - left - ConnectionBadgePadX * 2.f) / natural.x);
    const auto width = natural.x * scale + ConnectionBadgePadX * 2.f;
    const auto height = natural.y + padY * 2.f;
    const auto box
        = r::Rectangle{std::clamp(top.x - width * 0.5f, left, std::max(left, right - width)), top.y, width, height};
    const auto [fill, border, ink] = connectionBadgePaint();
    smooth::strokeRoundedRectangle(box, 1.f, ConnectionBadgeBorder, border);
    smooth::fillRoundedRectangle(box, 1.f, fill);
    font.DrawText(
        text,
        {box.x + ConnectionBadgePadX, box.y + (height - natural.y * scale) * 0.5f},
        size * scale,
        FontSpacing * scale,
        ink);
}

// The answer of a player to the ready check: a round mark on the edge of their circle at the lower right, or at the
// lower left when the stars are there, with ✓ for accepted, ✗ for declined, in the colors of the answer (the ones the
// circle of an animal takes). A picture can't take the color, so it gets a ring of it over its edge too
// (`hasRing`). The strokes are shapes, sharp at any size.
auto drawReadyCheckAnswer(
    const r::Vector2 center,
    const float radius,
    const bool isAccepted,
    const bool isOnLeft,
    const bool hasRing,
    const r::Color fill,
    const r::Color mark) -> void
{
    const auto thick = std::max(radius * 0.09f, 3.f);
    if (hasRing) { smooth::ring(center, radius - thick * 0.6f, radius + thick * 0.4f, fill); }
    const auto offset = radius * std::numbers::sqrt2_v<float> * 0.5f;
    const auto at = r::Vector2{center.x + (isOnLeft ? -offset : offset), center.y + offset};
    const auto markRadius = radius * 0.3f;
    // a rim of the background parts the mark from the circle under it
    smooth::fillCircle(at, markRadius + thick * 0.5f, getGuiColor(BACKGROUND_COLOR));
    smooth::fillCircle(at, markRadius, fill);
    const auto stroke = markRadius * 0.24f;
    const auto s = markRadius * 0.45f;
    const auto point = [&](const float dx, const float dy) { return r::Vector2{at.x + dx * s, at.y + dy * s}; };
    if (isAccepted) {
        // a dot at the corner joins the two strokes without a notch
        const auto corner = point(-0.25f, 0.6f);
        smooth::line(point(-0.9f, -0.05f), corner, stroke, mark);
        smooth::line(corner, point(0.95f, -0.65f), stroke, mark);
        smooth::fillCircle(corner, stroke * 0.5f, mark);
    } else {
        smooth::line(point(-0.75f, -0.75f), point(0.75f, 0.75f), stroke, mark);
        smooth::line(point(-0.75f, 0.75f), point(0.75f, -0.75f), stroke, mark);
    }
}

// A distinct avatar painted from shapes, so it is crisp at both lobby and table sizes and needs no icon glyph.
auto drawBotMark(const r::Vector2 center, const float radius, const r::Color ink, const r::Color cutout) -> void
{
    const auto at
        = [&](const float x, const float y) { return r::Vector2{center.x + x * radius, center.y + y * radius}; };
    smooth::line(at(0.f, -0.57f), at(0.f, -0.29f), radius * 0.08f, ink);
    smooth::fillCircle(at(0.f, -0.57f), radius * 0.10f, ink);
    smooth::line(at(-0.58f, 0.05f), at(0.58f, 0.05f), radius * 0.18f, ink);
    const auto corner = at(-0.49f, -0.31f);
    smooth::fillRoundedRectangle({corner.x, corner.y, radius * 0.98f, radius * 0.72f}, radius * 0.18f, ink);
    smooth::fillCircle(at(-0.20f, 0.05f), radius * 0.095f, cutout);
    smooth::fillCircle(at(0.20f, 0.05f), radius * 0.095f, cutout);
}

auto drawBotAvatar(const r::Vector2 center, const float radius) -> void
{
    const auto fill = getGuiColor(TEXTBOX, BASE_COLOR_NORMAL);
    const auto border = contrastingInk(getGuiColor(BUTTON, BORDER_COLOR_FOCUSED), fill, 3.f);
    smooth::fillCircle(center, radius, fill);
    smooth::ring(center, radius - std::max(radius * 0.045f, 1.f), radius, border);
    drawBotMark(center, radius, contrastingInk(getGuiColor(TEXTBOX, TEXT_COLOR_NORMAL), fill), fill);
}

auto drawConnectedPlayers() -> void
{
    if (not ctx().isLoggedIn or ctx().isGameStarted) { return; }
    static constexpr auto pad = VirtualH * 0.007f;
    static constexpr auto fontSpacingX = VirtualH * 0.02f;
    static const auto& fontName = ctx().fontM;
    static const auto& fontAvatar = ctx().fontL;
    static const auto fontNameSize = ctx().fontSizeM();
    static const auto fontAvatarSize = ctx().fontSizeL() * 1.2f;
    const auto [rectColorDefault, textColorDefault] = std::invoke([&] -> std::pair<r::Color, r::Color> {
        const auto& scheme = ctx().settingsMenu.loadedColorScheme;
        if (scheme == "genesis") { return {getGuiColor(BORDER_COLOR_DISABLED), getGuiColor(TEXT_COLOR_NORMAL)}; }
        if (scheme == "amber") { return {getGuiColor(TEXT_COLOR_NORMAL), getGuiColor(TEXT_COLOR_PRESSED)}; }
        if (scheme == "dark") { return {getGuiColor(BASE_COLOR_FOCUSED), getGuiColor(BASE_COLOR_NORMAL)}; }
        if (scheme == "cyber") { return {getGuiColor(TEXT_COLOR_NORMAL), getGuiColor(BASE_COLOR_DISABLED)}; }
        if (scheme == "jungle") { return {getGuiColor(TEXT_COLOR_NORMAL), getGuiColor(BASE_COLOR_NORMAL)}; }
        if (scheme == "lavanda") { return {getGuiColor(TEXT_COLOR_NORMAL), getGuiColor(BASE_COLOR_NORMAL)}; }
        if (scheme == "bluish") { return {getGuiColor(BASE_COLOR_PRESSED), getGuiColor(TEXT_COLOR_NORMAL)}; }
        return {getGuiColor(TEXT_COLOR_NORMAL), getGuiColor(BASE_COLOR_NORMAL)};
    });
    const auto players = pref::players();
    // Every player is drawn in one size, the circle and the name, however long the name: in a tile as high as the
    // circle and the name, and as wide, unless the name with its badge is wider. The tiles stay between AGREEMENTS and
    // FRIENDS: centered on the screen, or moved toward the side with more room, or closer to each other. Only when even
    // that isn't enough (three very long names), the badges go on the circles, so that the names alone are side by
    // side. The title and the buttons stay centered on the tiles.
    const auto maxSide = std::invoke([&] {
        const auto nameH = fontName.MeasureText("Ag", fontNameSize, FontSpacing).y;
        const auto avatarH = fontAvatar.MeasureText("Ag", fontAvatarSize, FontSpacing).y;
        return nameH + avatarH + pad * 1.5f + pad * 2.0f;
    });
    struct LobbyName {
        LeagueBadge badge;
        r::Vector2 textSize;
        float width{}; // with the badge beside the name
    };
    const auto botBadge = makeBotSeatBadge(fontName, fontNameSize);
    const auto badgeGap = fontNameSize * 0.25f;
    auto names = std::vector<LobbyName>{};
    for (const auto& player : players) {
        auto badge = makeLeagueBadge(fontName, fontNameSize, player.awards);
        const auto textSize = r::Vector2{fontName.MeasureText(player.name, fontNameSize, FontSpacing)};
        const auto width = textSize.x + (player.isBot ? badgeGap + botBadge.size.x : leagueBadgeRoom(badge, badgeGap));
        names.push_back({std::move(badge), textSize, width});
    }
    const auto roomLeft = BorderMargin + agreementsWidth() + fontSpacingX * 0.5f;
    const auto roomRight = VirtualW - BorderMargin - FriendsPanelW - fontSpacingX * 0.5f;
    const auto room = roomRight - roomLeft;
    const auto gaps = static_cast<float>(std::max<std::ptrdiff_t>(std::ssize(names) - 1, 0));
    const auto minGap = fontNameSize * 0.5f; // between two names
    // the width of the tiles without their margins, which are the gap between them
    const auto tileWidths = [&](const bool areBadgesBeside) {
        return names
            | rv::transform([&](const LobbyName& lobbyName) {
                   return std::max(maxSide - pad * 2.f, areBadgesBeside ? lobbyName.width : lobbyName.textSize.x);
               })
            | rng::to_vector;
    };
    const auto sumOf = [](const std::vector<float>& widths) { return rng::fold_left(widths, 0.f, std::plus{}); };
    const auto areBadgesBeside = sumOf(tileWidths(true)) + minGap * gaps <= room;
    const auto widths = tileWidths(areBadgesBeside);
    const auto gap = gaps > 0.f ? std::clamp((room - sumOf(widths)) / gaps, minGap, pad * 2.f + fontSpacingX) : 0.f;
    const auto totalWidth = sumOf(widths) + gap * gaps;
    const auto startX = totalWidth > room
        ? roomLeft + (room - totalWidth) * 0.5f
        : std::clamp((VirtualW - totalWidth) * 0.5f, roomLeft, roomRight - totalWidth);
    const auto centerX = startX + totalWidth * 0.5f;
    const auto y = (VirtualH - maxSide) / 2.0f;
    auto x = startX;
    for (auto&& [i, entry] : rv::zip(players, widths) | rv::enumerate) {
        const auto& [seat, tileW] = entry;
        const auto& name = seat.name;
        const auto [rectColor, preferredInk] = std::invoke([&]() -> std::pair<r::Color, r::Color> {
            const auto& scheme = ctx().settingsMenu.loadedColorScheme;
            const auto state = seat.readyCheckState;
            if (state == ReadyCheckState::ACCEPTED) {
                if (scheme == "dracula") { return {getGuiColor(TEXT_COLOR_FOCUSED), getGuiColor(BASE_COLOR_FOCUSED)}; }
                if (scheme == "genesis") { return {getGuiColor(TEXT_COLOR_PRESSED), getGuiColor(TEXT_COLOR_FOCUSED)}; }
                if (scheme == "amber") { return {getGuiColor(BASE_COLOR_PRESSED), getGuiColor(TEXT_COLOR_PRESSED)}; }
                if (scheme == "dark") { return {getGuiColor(BASE_COLOR_PRESSED), getGuiColor(TEXT_COLOR_FOCUSED)}; }
                if (scheme == "cyber") { return {getGuiColor(BASE_COLOR_PRESSED), getGuiColor(BASE_COLOR_DISABLED)}; }
                if (scheme == "jungle") { return {getGuiColor(TEXT_COLOR_FOCUSED), getGuiColor(BASE_COLOR_NORMAL)}; }
                if (scheme == "bluish") { return {greenColor(), r::Color::White()}; }
                return {getGuiColor(BASE_COLOR_PRESSED), getGuiColor(TEXT_COLOR_PRESSED)};
            }
            if (state == ReadyCheckState::DECLINED) {
                if (rng::contains(std::array{"dracula", "genesis", "cyber", "jungle", "lavanda"}, scheme)) {
                    return {getGuiColor(TEXT_COLOR_DISABLED), getGuiColor(BASE_COLOR_DISABLED)};
                }
                return {getGuiColor(BASE_COLOR_DISABLED), getGuiColor(TEXT_COLOR_DISABLED)};
            }
            return {rectColorDefault, textColorDefault};
        });
        const auto textColor = contrastingInk(preferredInk, rectColor);
        const auto& [badge, nameSize, nameWithBadgeW] = names[static_cast<std::size_t>(i)];
        const auto lineW = areBadgesBeside ? nameWithBadgeW : nameSize.x;
        const auto namePos = r::Vector2{x + (tileW - lineW) / 2.0f, y + maxSide - pad - nameSize.y};
        // under the circle, on the background of the lobby: in the color of its labels
        fontName.DrawText(name, namePos, fontNameSize, FontSpacing, getGuiColor(LABEL, TEXT_COLOR_NORMAL));
        // the player is a circle above the name: their picture, or their initial on a circle filled with the color
        // of their answer to the ready check
        const auto avatarTop = y + pad * 1.5f;
        const auto avatarSide = std::max(0.f, namePos.y - pad * 0.5f - avatarTop);
        const auto center = r::Vector2{x + tileW * 0.5f, avatarTop + avatarSide * 0.5f};
        const auto radius = avatarSide * 0.5f;
        const auto* picture = playerAvatarOf(seat);
        if (picture) {
            // on the background itself: a circle under it would show through its smooth edge as a rim
            drawAvatar(*picture, {center.x - radius, center.y - radius, avatarSide, avatarSide});
        } else if (seat.isBot) {
            drawBotAvatar(center, radius);
        } else {
            smooth::fillCircle(center, radius, rectColor);
            const auto initial = std::string{
                std::empty(name) ? std::string_view{"?"} : std::string_view{name}.substr(0, nextCharacter(name, 0))};
            const auto measured = fontAvatar.MeasureText(initial, fontAvatarSize, FontSpacing);
            const auto fit = radius * std::numbers::sqrt2_v<float> * 0.95f;
            const auto size = fontAvatarSize * std::min(1.f, fit / std::max({measured.x, measured.y, 1.f}));
            const auto avatarSize = fontAvatar.MeasureText(initial, size, FontSpacing);
            const auto avatarPos = r::Vector2{center.x - avatarSize.x * 0.5f, center.y - avatarSize.y * 0.5f};
            fontAvatar.DrawText(initial, avatarPos, size, FontSpacing, textColor);
        }
        if (const auto state = seat.readyCheckState;
            state == ReadyCheckState::ACCEPTED or state == ReadyCheckState::DECLINED) {
            drawReadyCheckAnswer(
                center,
                radius,
                state == ReadyCheckState::ACCEPTED,
                not areBadgesBeside,
                picture != nullptr,
                rectColor,
                textColor);
        }
        // The badge beside the name, or on the circle at its lower right.
        const auto badgeW = seat.isBot ? botBadge.size.x : badge.size.x;
        const auto markOffset = radius * std::numbers::sqrt2_v<float> * 0.5f;
        const auto badgeX = areBadgesBeside ? namePos.x + nameSize.x + badgeGap : center.x + markOffset - badgeW * 0.5f;
        const auto badgeY = areBadgesBeside ? namePos.y + nameSize.y * 0.5f : center.y + markOffset;
        if (seat.isBot) {
            drawBotSeatBadge(fontName, botBadge, badgeX, badgeY);
        } else {
            const auto badgeRect = drawLeagueBadge(fontName, badge, badgeX, badgeY);
            // Not when a window, e.g., the ladder, covers the badge.
            if (sceneOwnsMouse()) { showAwardsTooltip(badgeRect, seat.awards, badge.league); }
        }
        if (seat.disconnected) {
            drawConnectionBadge(connectionBadgeText(seat), {center.x, y + maxSide}, x, x + tileW);
        }
        x += tileW + gap;
    }
    const auto isFull = ctx().isPartyFull();
    const auto canStart = ctx().canStartGame();
    const auto isMatch = ctx().partyKind == PartyKind::MATCH;
    const auto playerCount = std::size(ctx().players);
    const auto hasBots = rng::any_of(players, &Player::isBot);
    // solo players who look for a match see how many of them there are
    const auto title = isPractice() ? ctx().localizeText(GameText::PracticeLabel)
        : isMatch and not isFull
        ? fmt::format("{} {}/{}", ctx().localizeText(GameText::SearchingForPlayers), playerCount, MinPlayers)
        : hasBots ? fmt::format("{} {}/{}", ctx().localizeText(GameText::CurrentPlayers), playerCount, MinPlayers)
                  : ctx().localizeText(GameText::CurrentPlayers);
    drawGuiLabelCentered(title, {centerX, y - ctx().fontSizeM()});
    ctx().lobbyTop = y - ctx().fontSizeM() * 1.5f; // with the title
    // The buttons are as wide as three usual tiles, whoever comes or leaves
    const auto buttonW = (maxSide * static_cast<float>(NumberOfPlayers)) //
        + (fontSpacingX * (static_cast<float>(NumberOfPlayers) - 1.f));
    static constexpr auto buttonH = layout::PrimaryH;
    const auto acceptDenyButtonsW = (buttonW - fontSpacingX) * 0.5f;
    const auto buttonY = y + maxSide + (fontSpacingX * 2.f);
    ctx().lobbyButtonsTop = buttonY;

    const auto showOddsSwitch = ctx().hasSubscription
        and not isMatch
        and canStart
        and ctx().partyKind == PartyKind::PARTY
        and ctx().startGameButton.isVisible
        and not isReadyCheckSucceeded()
        and not hasOtherHuman()
        and hasBots;
    const auto playY = showOddsSwitch ? buttonY + layout::ControlH + layout::Gap : buttonY;
    const auto mainButton = r::Rectangle{centerX - (buttonW * 0.5f), playY, buttonW, buttonH};
    const auto leaveButton = r::Rectangle{mainButton.x, playY + buttonH + layout::Gap, buttonW, layout::ControlH};
    if (isPractice()) { return; } // the ready check is over, and the first deal is about to be shown
    if (not canStart) {
        // Three play: a solo player can look for a match, and two can fill the last seat with a friend or a bot.
        if (isMatch) {
            if (drawRoundedButton(
                    mainButton, upperText(ctx().localizeText(GameText::CANCEL)).c_str(), UiSound::Cancel)) {
                sendLeaveParty();
            }
        } else if (playerCount == 1) {
            if (withGuiState(STATE_DISABLED, not lobbyActionAvailable(), [&] {
                    return drawRoundedButtonInput(mainButton, ctx().localizeText(GameText::FINDMATCH).c_str());
                })) {
                sendFindMatch();
            }
        } else {
            drawGuiLabelCentered(ctx().localizeText(GameText::FillLastSeat), {centerX, buttonY + buttonH * 0.5f});
            if (withGuiState(STATE_DISABLED, not lobbyActionAvailable(), [&] {
                    return drawRoundedButton(
                        leaveButton, upperText(ctx().localizeText(GameText::LEAVEPARTY)).c_str(), UiSound::Cancel);
                })) {
                sendLeaveParty();
            }
        }
        return;
    }
    if (showOddsSwitch) {
        const auto oddsRow = r::Rectangle{mainButton.x, buttonY, buttonW, layout::ControlH};
        const auto palette = roundedWindowUi::currentPalette();
        roundedWindowUi::surface(oddsRow, 15.f, palette.background, palette.line);
        if (roundedWindowUi::drawSceneSwitch(
                oddsRow, GameText::ShowDecisionOdds, ctx().practiceDecisionOdds, GameText::PracticeNotRecorded)) {
            if (ctx().practiceDecisionOdds) {
                saveToLocalStorage(PracticeDecisionOddsStorageKey, "true");
            } else {
                removeFromLocalStorage(PracticeDecisionOddsStorageKey);
            }
        }
    }
    // Everyone is ready: the game is about to start, nobody leaves it anymore
    if (not isMatch
        and not isReadyCheckSucceeded()
        and drawRoundedButton(
            leaveButton, upperText(ctx().localizeText(GameText::LEAVEPARTY)).c_str(), UiSound::Cancel)) {
        sendLeaveParty();
        return;
    }
    // The ready check has its own sounds for requests and answers, whether by button or shortcut.
    const auto readyButton = [](const r::Rectangle& bounds, const GameText label, const int key) {
        return isSceneKeyPressed(key) or drawRoundedButtonInput(bounds, upperText(ctx().localizeText(label)).c_str());
    };
    if (not isMatch and ctx().startGameButton.isVisible and readyButton(mainButton, GameText::PLAY, KEY_ENTER)) {
        sendReadyCheck(ReadyCheckState::REQUESTED);
        if (ctx().livePartySize() != MaxPlayers) { startReadyCheck(ctx().myPlayerId); }
        return;
    }
    // After accepting, a player can still cancel while waiting for the others.
    if (not ctx().readyCheckPopUp.isVisible
        and not ctx().startGameButton.isVisible
        and isReadyCheckAccepted(ctx().myPlayerId)
        and not isReadyCheckSucceeded()) {
        if (readyButton(mainButton, GameText::CANCEL, KEY_ESCAPE)) {
            ctx().myPlayer().readyCheckState = ReadyCheckState::DECLINED;
            sendReadyCheck(ReadyCheckState::DECLINED);
            evaluateReadyCheck(ctx().myPlayerId);
        }
        return;
    }
    if (not ctx().readyCheckPopUp.isVisible) { return; }
    const auto isAccepted
        = readyButton({mainButton.x, buttonY, acceptDenyButtonsW, buttonH}, GameText::ACCEPT, KEY_ENTER);
    const auto isDeclined = readyButton(
        {mainButton.x + acceptDenyButtonsW + fontSpacingX, buttonY, acceptDenyButtonsW, buttonH},
        GameText::DECLINE,
        KEY_ESCAPE);
    if (not isAccepted and not isDeclined) { return; }
    ctx().readyCheckPopUp.isVisible = false;
    ctx().myPlayer().readyCheckState = (isAccepted) //
        ? ReadyCheckState::ACCEPTED
        : ReadyCheckState::DECLINED;
    sendReadyCheck(ctx().myPlayer().readyCheckState);
    evaluateReadyCheck(ctx().myPlayerId);
}

// A row of the friends panel
enum class FriendsRowKind : std::uint8_t {
    IncomingHeading, // over the requests the player has got, with how many there are
    Incoming, // a request the player has got: ✓ accepts it, ✗ declines it
    NoFriends,
    Friend, // `+` invites the friend or asks to join their party; ✗ on the hovered row removes them
    OutgoingHeading,
    Outgoing, // a request the player has sent, which waits for the answer: ✗ withdraws it
};

struct FriendsRow {
    FriendsRowKind kind{};
    std::size_t index{}; // of the request or of the friend
};

[[nodiscard]] auto makeFriendsRows(const FriendsPanel& panel) -> std::vector<FriendsRow>
{
    using enum FriendsRowKind;
    auto rows = std::vector<FriendsRow>{};
    if (not std::empty(panel.incoming)) { rows.push_back({.kind = IncomingHeading, .index = 0}); }
    for (auto i = 0uz; i < std::size(panel.incoming); ++i) { rows.push_back({.kind = Incoming, .index = i}); }
    if (std::empty(panel.friends)) { rows.push_back({.kind = NoFriends, .index = 0}); }
    for (auto i = 0uz; i < std::size(panel.friends); ++i) { rows.push_back({.kind = Friend, .index = i}); }
    if (not std::empty(panel.outgoing)) { rows.push_back({.kind = OutgoingHeading, .index = 0}); }
    for (auto i = 0uz; i < std::size(panel.outgoing); ++i) { rows.push_back({.kind = Outgoing, .index = i}); }
    return rows;
}

// Walk a closed outline by distance, not angle, so the highlight moves at constant speed with a fading tail.
auto drawBorderTrail(const std::span<const Vector2> path, const float width, const Color color, const double now)
    -> void
{
    if (path.size() < 3 or width <= 0.f or color.a == 0) { return; }
    auto distance = std::vector<float>{0.f};
    distance.reserve(path.size() + 1);
    for (auto i = 0uz; i < path.size(); ++i) {
        distance.push_back(distance.back() + Vector2Distance(path[i], path[(i + 1) % path.size()]));
    }
    if (distance.back() <= 0.f) { return; }
    constexpr auto lapTime = 1.55; // seconds clockwise around the outline
    constexpr auto headFade = 0.08f; // short fade from the head into the tail
    constexpr auto minOpacity = 0.20f; // the dimmest part is still visible
    const auto head = static_cast<float>(std::fmod(now, lapTime) / lapTime);
    const auto pointAt = [&](const float phase) {
        const auto offset = (phase - std::floor(phase)) * distance.back();
        const auto next = std::upper_bound(distance.begin(), distance.end(), offset);
        const auto i = std::min(static_cast<std::size_t>(next - distance.begin() - 1), path.size() - 1);
        const auto span = distance[i + 1] - distance[i];
        const auto t = span > 0.f ? (offset - distance[i]) / span : 0.f;
        return Vector2Lerp(path[i], path[(i + 1) % path.size()], t);
    };
    // Sample the color ramp along the loop, retaining the original vertices.
    constexpr auto samples = 48;
    auto phases = std::vector<float>{0.f, headFade};
    phases.reserve(samples + path.size() + 2);
    for (auto i = 1; i < samples; ++i) { phases.push_back(static_cast<float>(i) / static_cast<float>(samples)); }
    for (auto i = 0uz; i < path.size(); ++i) {
        const auto offset = distance[i] / distance.back() - head;
        const auto phase = offset - std::floor(offset);
        if (phase > 0.0001f and phase < 0.9999f) { phases.push_back(phase); }
    }
    rng::sort(phases);
    auto points = std::vector<Vector2>{};
    auto colors = std::vector<Color>{};
    points.reserve(phases.size());
    colors.reserve(phases.size());
    auto previous = -1.f;
    for (const auto phase : phases) {
        if (phase - previous < 0.0001f) { continue; }
        previous = phase;
        const auto fade = phase < headFade ? 1.f - phase / headFade : (phase - headFade) / (1.f - headFade);
        const auto opacity = fade * fade * (3.f - 2.f * fade);
        points.push_back(pointAt(head + phase));
        auto ink = color;
        ink.a = static_cast<unsigned char>(std::lround(color.a * std::lerp(minOpacity, 1.f, opacity)));
        colors.push_back(ink);
    }
    smooth::strokeClosed(points, width, colors);
}

auto drawPartyInviteTrail(
    const r::Rectangle& bounds, const float radius, const float width, const Color color, const double now) -> void
{ drawBorderTrail(smooth::roundedRectanglePoints(bounds - width, radius - width * 0.5f), width, color, now); }

struct FriendActionLook {
    Color accent;
    std::optional<Color> turnInk;
    float idleAngle{};
    float turnAngle{};
    bool isCheck{};
};

[[nodiscard]] auto invitationActionLook() -> FriendActionLook
{ return {.accent = greenColor(), .turnInk = redColor(), .turnAngle = 135.f}; }

[[nodiscard]] auto removalActionLook() -> FriendActionLook
{ return {.accent = redColor(), .turnInk = {}, .idleAngle = 45.f, .turnAngle = 90.f}; }

struct FriendActionState {
    bool wasPending{};
    bool isPending{};
    bool isVisible{};
    bool isHovered{};
    bool isHeld{};
    bool isEnabled{};
    bool turns{};
};

auto paintFriendAction(
    const r::Rectangle& button,
    const Color rowFill,
    const FriendActionLook& look,
    const FriendActionState& state,
    const float alpha,
    const float pendingMix,
    const float turnMix,
    const std::optional<double> trailTime) -> void
{
    const auto scale = std::max(alpha, 0.5f);
    const auto box = button - (button.width - 40.f * scale);
    const auto accent = look.accent;
    const auto fill = state.isEnabled ? actionButtonFill(accent, state.isHovered and not state.isPending, state.isHeld)
                                      : static_cast<Color>(getGuiColor(BUTTON, BASE_COLOR_DISABLED));
    const auto radius = 4.5f * scale;
    roundedWindowUi::surface(
        box,
        radius,
        Fade(ColorLerp(fill, rowFill, pendingMix), alpha),
        Fade(ColorLerp(actionButtonBorder(fill), rowFill, pendingMix), alpha),
        1.5f * scale);
    if (pendingMix > 0.f and trailTime) {
        drawPartyInviteTrail(box, radius, 3.f * scale, Fade(accent, pendingMix * alpha), *trailTime);
    }

    const auto idleInk = state.isEnabled ? WHITE : static_cast<Color>(getGuiColor(BUTTON, TEXT_COLOR_DISABLED));
    const auto pendingInk = look.turnInk ? fieldTextColor(ColorLerp(accent, rowFill, 0.15f), rowFill) : accent;
    const auto pendingInkMix
        = look.turnInk ? std::max(0.f, pendingMix - turnMix) / std::max(1.f - turnMix, 0.001f) : pendingMix;
    auto ink = ColorLerp(idleInk, pendingInk, pendingInkMix);
    if (look.turnInk) { ink = ColorLerp(ink, *look.turnInk, turnMix); }
    const auto center = Vector2{button.x + button.width * 0.5f, button.y + button.height * 0.5f};
    const auto mark = Fade(ink, alpha);
    if (look.isCheck) {
        const auto point = [center, scale](const float x, const float y) {
            return Vector2{center.x + x * scale, center.y + y * scale};
        };
        const auto corner = point(-2.f, 5.f);
        const auto stroke = 4.f * scale;
        smooth::line(point(-8.f, -1.f), corner, stroke, mark);
        smooth::line(corner, point(8.f, -6.f), stroke, mark);
        smooth::fillCircle(corner, stroke * 0.5f, mark);
    } else {
        const auto angle = look.idleAngle * DEG2RAD + turnMix * look.turnAngle * DEG2RAD;
        smooth::cross(center, 9.f * scale, 5.5f * scale, angle, mark);
    }
}

auto drawFriendAction(
    FriendsPanel::ActionMotions& motions,
    const r::Rectangle& button,
    const Color rowFill,
    const PlayerId& id,
    const double now,
    const FriendActionLook& look,
    const FriendActionState& state) -> void
{
    auto it = motions.find(id);
    if (it == motions.end()) {
        if (not state.isVisible) { return; }
        it = motions.try_emplace(id).first;
        // A pending button returns fully visible when its row scrolls back into view.
        it->second.reveal.to = state.wasPending;
        it->second.pending.to = state.wasPending;
    }
    auto& motion = it->second;
    motion.isDrawn = true;
    constexpr auto revealDuration = 0.15;
    constexpr auto morphDuration = 0.18;
    const auto wasHidden = motion.reveal.value(now, revealDuration) <= 0.f;
    motion.reveal.aim(state.isVisible, now, revealDuration, state.isVisible and wasHidden ? 0.5f : 0.f);
    motion.pending.aim(state.isPending, now, morphDuration);
    motion.turn.aim(state.turns, now, morphDuration);
    const auto alpha = motion.reveal.value(now, revealDuration);
    if (alpha <= 0.f) {
        motions.erase(it);
        return;
    }
    paintFriendAction(
        button,
        rowFill,
        look,
        state,
        alpha,
        motion.pending.value(now, morphDuration),
        motion.turn.value(now, morphDuration),
        now);
}

[[nodiscard]] auto trackFriendRequestPress(
    std::optional<FriendRequestPress>& press,
    const PlayerId& id,
    const UserRelation relation,
    const bool pointsAtButton) -> bool
{
    if (pointsAtButton and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) {
        press = FriendRequestPress{.id = id, .relation = relation, .isArmed = true};
    }
    if (not press or press->id != id) { return false; }
    press->isArmed = press->isArmed and pointsAtButton and press->relation == relation;
    return press->isArmed;
}

[[nodiscard]] auto drawAcceptFriendRequestButton(const r::Rectangle& button, const bool isMouse) -> bool
{
    const auto state = guiButtonState(button);
    const auto isEnabled = state != STATE_DISABLED;
    const auto isHovered = isMouse and (state == STATE_FOCUSED or state == STATE_PRESSED);
    if (isMouse and isEnabled and r::Mouse::GetPosition().CheckCollision(button)) {
        if (isHovered) { ctx().friendsPanel.pointsAtFriendAction = true; }
        ctx().tooltip = ctx().localizeText(GameText::AcceptFriendRequest);
    }
    paintFriendAction(
        button,
        getGuiColor(BACKGROUND_COLOR),
        {.accent = greenColor(), .turnInk = {}, .isCheck = true},
        {.isHovered = isHovered, .isHeld = state == STATE_PRESSED, .isEnabled = isEnabled},
        1.f,
        0.f,
        0.f,
        std::nullopt);
    // Keep raygui's pointer ownership, hit box and click behavior, but use the friend-action paint.
    return roundedWindowUi::withoutGuiPaint([&] { return GuiButton(button, nullptr) != 0; });
}

[[nodiscard]] auto drawPanelFriendRequestButton(
    const r::Rectangle& button, const PlayerId& id, const UserRelation relation, const double now, const bool isMouse)
    -> bool
{
    auto& panel = ctx().friendsPanel;
    auto& press = panel.requestPress;
    const auto isWithdraw = relation == UserRelation::RELATION_REQUEST_SENT;
    const auto isEnabled = GuiGetState() != STATE_DISABLED and (not isWithdraw or ctx().ws != 0);
    // The scene's raygui controls are locked until the captured gesture ends.
    const auto acceptsPointer = press ? press->id == id and press->relation == relation : not GuiIsLocked();
    const auto pointsAtButton = isMouse
        and isEnabled
        and acceptsPointer
        and not panel.invitePress
        and not panel.removePress
        and not guiControlExclusiveMode
        and r::Mouse::GetPosition().CheckCollision(button);
    const auto isArmed
        = (not press or press->relation == relation) and trackFriendRequestPress(press, id, relation, pointsAtButton);
    const auto isHeld = isArmed and r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON);
    if (pointsAtButton) {
        panel.pointsAtFriendAction = true;
        ctx().tooltip = ctx().localizeText(isWithdraw ? GameText::CancelFriendRequest : GameText::DeclineFriendRequest);
    }
    auto& motions = panel.requestMotions(relation);
    if (not isWithdraw) {
        // Decline is always visible; only the cross turns.
        const auto [it, inserted] = motions.try_emplace(id);
        if (inserted) { it->second.reveal.to = true; }
    }
    drawFriendAction(
        motions,
        button,
        getGuiColor(BACKGROUND_COLOR),
        id,
        now,
        isWithdraw ? invitationActionLook() : removalActionLook(),
        {.wasPending = isWithdraw,
         .isPending = isWithdraw,
         .isVisible = true,
         .isHovered = pointsAtButton,
         .isHeld = isHeld,
         .isEnabled = isEnabled,
         .turns = isWithdraw ? pointsAtButton : isHeld});
    return withClickSound(isArmed and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON), UiSound::Cancel);
}

// The whole row is the invitation's target (easier to hit on a touch screen), except where the removal is.
// Returns whether the pointer is on it and it shows its tooltip.
auto drawPartyInviteButton(
    const r::Rectangle& button,
    const r::Rectangle& row,
    const std::optional<r::Rectangle>& removal,
    const Color rowFill,
    const PlayerId& id,
    const FriendsPanel::PartyAction action,
    const double now,
    const bool isRowHovered,
    const bool isShownOnHover,
    const bool canSend,
    const bool isPending) -> bool
{
    auto& panel = ctx().friendsPanel;
    const auto isInvite = action.kind == PartyInviteKind::INVITE;
    const auto isRevealedByHover = isRowHovered and isShownOnHover;
    const auto mouse = r::Mouse::GetPosition();
    const auto pointsAtButton = isRevealedByHover
        and not panel.removePress
        and mouse.CheckCollision(row)
        and not(removal and mouse.CheckCollision(*removal));
    const auto isActionHovered = pointsAtButton and ctx().ws != 0 and (isPending or canSend);
    auto pending = isPending;
    if (isActionHovered and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) {
        panel.invitePress
            = FriendsPanel::InvitePress{.id = id, .action = action, .isCancel = isPending, .isArmed = true};
    }
    auto& press = panel.invitePress;
    if (press and press->id == id) {
        press->isArmed
            = press->isArmed and isActionHovered and press->action == action and press->isCancel == isPending;
        if (press->isArmed and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON)) {
            playSound(press->isCancel ? UiSound::Cancel : UiSound::Send);
            auto captured = press->action;
            if (press->isCancel) {
                if (sendCancelPartyInvite(id, captured.kind, captured.joinRequestId)) {
                    panel.invited.erase(id);
                    pending = false;
                }
            } else {
                if (captured.kind == PartyInviteKind::JOIN_REQUEST) { captured.joinRequestId = nextJoinRequestId(); }
                if (sendPartyInvite(id, captured.kind, captured.joinRequestId)) {
                    panel.invited.insert_or_assign(id, captured);
                    pending = true;
                }
            }
        }
    }
    // After withdrawing, the row can still be here even though a new invitation is unavailable.
    const auto isEnabled = (canSend or pending) and ctx().ws != 0;
    if (pointsAtButton and isEnabled) {
        panel.pointsAtFriendAction = true;
        const auto tooltip = isInvite ? (pending ? GameText::PartyInvitePending : GameText::InviteToParty)
                                      : (pending ? GameText::PartyJoinRequestPending : GameText::AskToJoinParty);
        ctx().tooltip = ctx().localizeText(tooltip);
    }

    const auto isHeld = press and press->isArmed and press->id == id and r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON);
    drawFriendAction(
        panel.inviteMotion,
        button,
        rowFill,
        id,
        now,
        invitationActionLook(),
        {.wasPending = isPending,
         .isPending = pending,
         .isVisible = isRevealedByHover or pending,
         .isHovered = isActionHovered,
         .isHeld = isHeld,
         .isEnabled = isEnabled,
         .turns = pending and isActionHovered});
    return pointsAtButton and isEnabled;
}

auto drawRemoveFriendButton(
    const r::Rectangle& button, const Color rowFill, const PlayerId& id, const double now, const bool isRowHovered)
    -> void
{
    auto& panel = ctx().friendsPanel;
    auto& press = panel.removePress;
    const auto wasPending = panel.friendToRemove == id;
    const auto isEnabled = GuiGetState() != STATE_DISABLED and (not panel.friendToRemove or wasPending);
    // Raygui is locked for the rest of a captured gesture; the row still checks scene ownership.
    const auto acceptsPointer = press ? press->id == id and press->isArmed : not GuiIsLocked();
    const auto pointsAtButton = isRowHovered
        and isEnabled
        and not panel.invitePress
        and acceptsPointer
        and not guiControlExclusiveMode
        and r::Mouse::GetPosition().CheckCollision(button);
    if (not press and pointsAtButton and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) {
        press = FriendsPanel::RemovePress{.id = id, .isCancel = wasPending, .isArmed = true};
    }
    if (press and press->id == id) {
        press->isArmed = press->isArmed and pointsAtButton and press->isCancel == wasPending;
        if (press->isArmed and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON)) {
            playSound(press->isCancel ? UiSound::Cancel : UiSound::Open);
            if (press->isCancel) {
                panel.friendToRemove.reset();
            } else {
                panel.friendToRemove = id;
                const auto popUp = lobbyPopUpRect();
                panel.removeConfirmation.windowBoxPos = r::Vector2{popUp.x, popUp.y};
                raiseWindow(WindowId::RemoveFriend);
            }
        }
    }

    const auto pending = panel.friendToRemove == id;
    if (pointsAtButton) {
        panel.pointsAtFriendAction = true;
        ctx().tooltip = ctx().localizeText(pending ? GameText::CancelFriendRemoval : GameText::RemoveFromFriends);
    }
    const auto isHeld = press and press->id == id and press->isArmed and r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON);
    drawFriendAction(
        panel.removeMotion,
        button,
        rowFill,
        id,
        now,
        removalActionLook(),
        {.wasPending = wasPending,
         .isPending = pending,
         .isVisible = isRowHovered or pending,
         .isHovered = pointsAtButton,
         .isHeld = isHeld,
         .isEnabled = isEnabled,
         .turns = isHeld or (pending and pointsAtButton)});
}

[[nodiscard]] auto formatFriendLastSeen(const std::int64_t seconds) -> std::string
{
    const auto format = [](const GameText text, const std::int64_t count) {
        return fmt::format(fmt::runtime(ctx().localizeText(text)), count);
    };
    const auto minutes = seconds / 60;
    const auto hours = minutes / 60;
    if (minutes < 1) { return ctx().localizeText(GameText::LastSeenJustNow); }
    if (hours < 1) { return format(GameText::LastSeenMinutesAgo, minutes); }
    // Keep the more helpful hour count until two whole days have passed.
    if (hours < 48) { return format(GameText::LastSeenHoursAgo, hours); }
    return format(GameText::LastSeenDaysAgo, hours / 24);
}

// The friends of the player in the lobby, with the friend requests that wait for an answer. On top the requests the
// player has got, which they accept (✓) or decline (✗); then the friends: who is online, `+`, which invites a friend or
// asks to join their party, and ✗ on the hovered row, which opens a removal confirmation; at the end the requests the
// player has sent (the + turns into × on hover to withdraw one). Below the group, ADD BOT fills one empty seat.
auto drawFriendsPanel(const float reservedTop, const float maxHeight) -> void
{
    auto& panel = ctx().friendsPanel;
    if (not ctx().isLoggedIn or ctx().isGameStarted or isPractice()) {
        panel.inviteMotion.clear();
        panel.invitePress.reset();
        panel.removeMotion.clear();
        panel.removePress.reset();
        panel.declineMotion.clear();
        panel.withdrawMotion.clear();
        panel.requestPress.reset();
        return;
    }
    if (panel.friendToRemove and ctx().players.contains(*panel.friendToRemove)) { panel.friendToRemove.reset(); }
    const auto now = ctx().window.GetTime();
    if (now - panel.requestedAt >= FriendsPanel::RefreshPeriod) {
        panel.requestedAt = now;
        sendFriendsRequest();
    }
    for (auto& [id, motion] : panel.inviteMotion) { motion.isDrawn = false; }
    for (auto& [id, motion] : panel.removeMotion) { motion.isDrawn = false; }
    for (auto& [id, motion] : panel.declineMotion) { motion.isDrawn = false; }
    for (auto& [id, motion] : panel.withdrawMotion) { motion.isDrawn = false; }
    static constexpr auto rowH = layout::ControlH;
    static constexpr auto pad = layout::Pad;
    static constexpr auto dotR = 7.92f;
    static constexpr auto buttonS = layout::CompactH;
    static constexpr auto buttonGap = layout::IconGap;
    static constexpr auto addButtonH = layout::ControlH;
    static constexpr auto addButtonGap = layout::Gap;
    static constexpr auto fixedHeight = pad * 2.f + addButtonGap + addButtonH;
    static constexpr auto botButtonRoom = addButtonGap + addButtonH;
    static constexpr auto panelW = FriendsPanelW;
    const auto isSoloParty = ctx().partyKind == PartyKind::PARTY and ctx().livePartySize() == 1;
    // the party is full, or the player looks for a match: nobody is invited
    const auto canInvite = not ctx().isGameStarted
        and lobbyActionAvailable()
        and not ctx().isPartyFull()
        and ctx().partyKind == PartyKind::PARTY;
    const auto ownBotCount = static_cast<std::uint32_t>(rng::count_if(players(), &Player::isBot));
    // only who has no party asks to be let into one
    const auto isSolo = canInvite and isSoloParty;
    auto decline = std::optional<PlayerId>{};
    auto withdraw = std::optional<PlayerId>{};
    withGuiFont(ctx().fontS, [&] {
        using enum FriendsRowKind;
        const auto rows = makeFriendsRows(panel);
        // Reserve both buttons, then fit whole rows within the height of AGREEMENTS.
        const auto maxPanelH = maxHeight - botButtonRoom;
        const auto maxRows = static_cast<std::size_t>(std::max(0.f, (maxPanelH - fixedHeight) / rowH));
        const auto shownRows = std::min(std::size(rows), maxRows);
        const auto maxFirstRow = std::size(rows) - shownRows;
        const auto rowCount = static_cast<float>(shownRows);
        const auto panelH = maxFirstRow > 0 ? maxPanelH : fixedHeight + rowH * rowCount;
        const auto panelY = reservedTop + (VirtualH - reservedTop - panelH - botButtonRoom) * 0.5f;
        const auto bounds = r::Rectangle{VirtualW - BorderMargin - panelW, panelY, panelW, panelH};
        roundedWindowUi::drawGroup(bounds, ctx().localizeText(GameText::FRIENDS));
        const auto top = bounds.y + pad;
        const auto addButton
            = r::Rectangle{bounds.x + pad, bounds.y + panelH - pad - addButtonH, panelW - pad * 2.f, addButtonH};
        if (drawRoundedButton(addButton, ctx().localizeText(GameText::FindFriendsTitle).c_str(), UiSound::Open)) {
            ctx().findFriendsWindow.show();
        }
        const auto botButton
            = r::Rectangle{addButton.x, bounds.y + bounds.height + addButtonGap, addButton.width, addButton.height};
        if (withGuiState(STATE_DISABLED, not canAddBot(), [&] {
                return drawRoundedButton(botButton, ctx().localizeText(GameText::AddBot).c_str(), UiSound::AddBot);
            })) {
            sendAddBot();
        }
        const auto mousePos = r::Mouse::GetPosition();
        const auto isMouse = sceneOwnsMouse();
        auto isScrolling = false;
        auto rowHitRight = bounds.x + panelW;
        if (maxFirstRow > 0) {
            const auto trackH = rowH * rowCount;
            // as wide as the other scroll bars of the game, at the right edge inside the border
            const auto barW = static_cast<float>(ScrollBarWidth);
            const auto track = r::Rectangle{bounds.x + panelW - barW - 1.f, top, barW, trackH};
            const auto thumbH = trackH * rowCount / static_cast<float>(std::size(rows));
            // the bar is grabbed a little beside it as well, between the buttons and the edge of the panel
            const auto grab = r::Rectangle{track.x - pad * 0.3f, track.y, track.width + pad * 0.3f, trackH};
            rowHitRight = grab.x;
            if (isMouse
                and not panel.invitePress
                and not panel.removePress
                and not panel.requestPress
                and r::Mouse::IsButtonDown(MOUSE_BUTTON_LEFT)
                and mousePos.CheckCollision(grab)) {
                isScrolling = true;
                const auto part = std::clamp((mousePos.y - track.y - thumbH * 0.5f) / (trackH - thumbH), 0.f, 1.f);
                panel.firstRow = static_cast<std::size_t>(std::lround(part * static_cast<float>(maxFirstRow)));
            } else if (
                const auto wheel = r::Mouse::GetWheelMove();
                isMouse and wheel != 0.f and mousePos.CheckCollision(bounds)) {
                isScrolling = true;
                const auto row = static_cast<std::ptrdiff_t>(panel.firstRow) - (wheel > 0.f ? 1 : -1);
                panel.firstRow = static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, row));
            }
            panel.firstRow = std::min(panel.firstRow, maxFirstRow);
            const auto thumbY
                = track.y + (trackH - thumbH) * static_cast<float>(panel.firstRow) / static_cast<float>(maxFirstRow);
            const auto state = isMouse and mousePos.CheckCollision(grab)
                ? (r::Mouse::IsButtonDown(MOUSE_BUTTON_LEFT) ? STATE_PRESSED : STATE_FOCUSED)
                : STATE_NORMAL;
            roundedWindowUi::drawScrollRail(track, {track.x, thumbY, track.width, thumbH}, state);
        } else {
            panel.firstRow = 0;
        }
        // Enclose each party in one outline, the player's own in the focus color of the scheme. If scrolling cuts
        // through a party, leave that edge open so it doesn't look like a separate party at the edge of the viewport.
        const auto outlineLeft = bounds.x + pad * 0.3f;
        const auto outlineRight = bounds.x + panelW - (maxFirstRow > 0 ? ScrollBarWidth + 5.f : pad * 0.3f);
        const auto otherOutlineColor = r::Color{getGuiColor(BORDER_COLOR_NORMAL)};
        const auto ownOutlineColor = r::Color{getGuiColor(BORDER_COLOR_FOCUSED)};
        const auto visibleEnd = panel.firstRow + shownRows;
        // the rows of the friends follow the requests the player has got
        const auto friendsRow
            = static_cast<std::size_t>(rng::distance(std::begin(rows), rng::find(rows, Friend, &FriendsRow::kind)));
        // drawn after the rows, over the highlight of a hovered row
        const auto drawPartyOutlines = [&] {
            for (auto first = 0uz; first < std::size(panel.friends);) {
                const auto& f = panel.friends[first];
                auto end = first + 1;
                // a friend who has just come to the table may still be listed in their old party
                if (f.partyId == 0
                    or f.partySize <= 1
                    or (f.partyId != panel.viewerTableId and ctx().isLivePlayer(f.id))) {
                    first = end;
                    continue;
                }
                while (end < std::size(panel.friends) and panel.friends[end].partyId == f.partyId) { ++end; }
                const auto outlineColor = f.partyId == panel.viewerTableId ? ownOutlineColor : otherOutlineColor;
                const auto firstRow = friendsRow + first;
                const auto endRow = friendsRow + end;
                if (firstRow < visibleEnd and endRow > panel.firstRow) {
                    // The whole party is outlined, then clipped to the visible rows: a party cut by scrolling
                    // stays open at that edge.
                    static constexpr auto thick = 2.f;
                    static constexpr auto radius = 10.f; // around the highlight of a hovered row (9)
                    const auto rowY = [&](const std::size_t row) {
                        return top + rowH * (static_cast<float>(row) - static_cast<float>(panel.firstRow));
                    };
                    const auto y1 = rowY(firstRow) + 3.f - thick * 0.5f;
                    const auto y2 = rowY(endRow) - 3.f + thick * 0.5f;
                    const auto x1 = outlineLeft - thick * 0.5f;
                    const auto x2 = outlineRight + thick * 0.5f;
                    beginClip(x1, top, x2 - x1, rowH * rowCount);
                    strokeInsetRoundedRectangle({x1, y1, x2 - x1, y2 - y1}, radius, thick, outlineColor);
                    EndScissorMode();
                }
                first = end;
            }
        };
        // the buttons move left just enough to leave room for the scroll bar
        static constexpr auto barGap = 8.f;
        const auto rightEdge = maxFirstRow > 0
            ? std::min(panelW - pad, panelW - static_cast<float>(ScrollBarWidth) - 1.f - barGap)
            : panelW - pad;
        // All player rows share the same columns, even while a picture is still loading.
        static constexpr auto avatarS = layout::CompactH;
        const auto textX = bounds.x + pad;
        const auto avatarX = textX + dotR * 2.f + pad * 0.5f; // after the friends' status dots
        const auto nameX = avatarX + avatarS + pad * 0.4f;
        const auto panelFill = getGuiColor(BACKGROUND_COLOR);
        const auto drawRowAvatar = [&](const auto& entry, const float centerY, const bool isDim, const Color under) {
            constexpr auto radius = avatarS * 0.5f;
            if (const auto* picture = avatarOf(entry.id, entry.avatarVersion)) {
                drawAvatar(*picture, {avatarX, centerY - radius, avatarS, avatarS}, isDim ? Fade(WHITE, 0.5f) : WHITE);
                return;
            }
            // Match the initial drawn in the profile and at the table. Blend the whole badge toward the
            // row underneath it, as for a picture, instead of layering translucent letter and circle.
            const auto ink = [&](const Color color) { return isDim ? ColorLerp(under, color, 0.5f) : color; };
            const auto center = r::Vector2{avatarX + radius, centerY};
            smooth::fillCircle(center, radius, ink(getGuiColor(TEXTBOX, BASE_COLOR_NORMAL)));
            smooth::ring(center, radius - 1.5f, radius, ink(getGuiColor(TEXTBOX, BORDER_COLOR_NORMAL)));
            const auto name = PlayerNameView{entry.name};
            const auto letter
                = std::string{std::empty(name) ? std::string_view{"?"} : name.substr(0, nextCharacter(name, 0))};
            const auto& font = ctx().fontS;
            const auto size = avatarS * 0.72f;
            const auto extent = font.MeasureText(letter, size, FontSpacing);
            font.DrawText(
                letter,
                {center.x - extent.x * 0.5f, center.y - extent.y * 0.5f},
                size,
                FontSpacing,
                ink(getGuiColor(TEXTBOX, TEXT_COLOR_NORMAL)));
        };
        const auto dimLabel = [](const r::Rectangle& rect, const std::string& text) {
            withGuiState(STATE_DISABLED, true, [&] { GuiLabel(rect, text.c_str()); });
        };
        const auto pendingText = ctx().localizeText(GameText::Pending);
        const auto pendingSize = ctx().fontS.MeasureText(pendingText, ctx().fontSizeS(), FontSpacing);
        const auto pendingLeft = [&](const r::Rectangle& button) { return button.x - pad * 0.5f - pendingSize.x; };
        const auto drawPending = [&](const float x, const float centerY, const Color under) {
            ctx().fontS.DrawText(
                pendingText,
                {x, centerY - pendingSize.y * 0.5f},
                ctx().fontSizeS(),
                FontSpacing,
                mutedTextColor(LABEL, under));
        };
        for (auto i = 0uz; i < shownRows; ++i) {
            const auto rowIndex = panel.firstRow + i;
            const auto& row = rows[rowIndex];
            const auto rowTop = top + rowH * static_cast<float>(i);
            const auto centerY = rowTop + rowH * 0.5f;
            const auto button
                = r::Rectangle{bounds.x + rightEdge - buttonS, centerY - buttonS * 0.5f, buttonS, buttonS};
            const auto secondButton = r::Rectangle{button.x - buttonGap - buttonS, button.y, buttonS, buttonS};
            // a line between the sections
            const auto isFirstOfFriends = (row.kind == Friend or row.kind == NoFriends)
                and rowIndex > 0
                and rows[rowIndex - 1].kind == Incoming;
            if (i > 0 and (row.kind == IncomingHeading or row.kind == OutgoingHeading or isFirstOfFriends)) {
                DrawLineEx(
                    {bounds.x + pad, rowTop}, {bounds.x + rightEdge, rowTop}, 1.f, Fade(mutedTextColor(LABEL), 0.6f));
            }
            switch (row.kind) {
            case IncomingHeading: {
                dimLabel(
                    {textX, rowTop, rightEdge - pad, rowH},
                    fmt::format("{} ({})", ctx().localizeText(GameText::FriendRequests), std::size(panel.incoming)));
                break;
            }
            case OutgoingHeading: {
                dimLabel({textX, rowTop, rightEdge - pad, rowH}, ctx().localizeText(GameText::SentRequests));
                break;
            }
            case NoFriends: {
                dimLabel({textX, rowTop, panelW - pad * 2.f, rowH}, ctx().localizeText(GameText::NoFriends));
                break;
            }
            case Incoming: {
                const auto request = panel.incoming[row.index]; // a copy: the button may take it from the list
                drawRowAvatar(request, centerY, false, panelFill);
                GuiLabel({nameX, rowTop, secondButton.x - nameX - pad * 0.5f, rowH}, request.name.c_str());
                if (drawAcceptFriendRequestButton(button, isMouse)) {
                    playSound(UiSound::Confirm);
                    sendFriendRequestReply(request.id, true);
                } else if (
                    drawPanelFriendRequestButton(
                        secondButton,
                        request.id,
                        UserRelation::RELATION_REQUEST_RECEIVED,
                        now,
                        isMouse and not isScrolling)) {
                    decline = request.id;
                }
                break;
            }
            case Outgoing: {
                const auto request = panel.outgoing[row.index];
                const auto pendingX = pendingLeft(button);
                drawRowAvatar(request, centerY, true, panelFill);
                dimLabel({nameX, rowTop, pendingX - nameX - pad * 0.5f, rowH}, request.name);
                drawPending(pendingX, centerY, getGuiColor(BACKGROUND_COLOR));
                if (drawPanelFriendRequestButton(
                        button, request.id, UserRelation::RELATION_REQUEST_SENT, now, isMouse and not isScrolling)) {
                    withdraw = request.id;
                }
                break;
            }
            case Friend: {
                const auto f = panel.friends[row.index];
                // Use the entire row except the scroll rail. The highlight is immediate and stays behind the
                // avatar, text, party outline and both actions.
                const auto isHovered = isMouse
                    and not isScrolling
                    and mousePos.y >= rowTop
                    and mousePos.y < rowTop + rowH
                    and mousePos.x >= bounds.x
                    and mousePos.x < rowHitRight;
                const auto rowFill = isHovered ? ColorLerp(panelFill, getGuiColor(TEXT_COLOR_NORMAL), 0.09f)
                                               : static_cast<Color>(panelFill);
                if (isHovered) {
                    constexpr auto inset = 2.f;
                    const auto stripe = r::Rectangle{
                        outlineLeft + inset,
                        rowTop + inset,
                        outlineRight - outlineLeft - 2.f * inset,
                        rowH - 2.f * inset};
                    roundedWindowUi::surface(stripe, 9.f, rowFill);
                }
                const auto isOnline = f.isOnline();
                const auto isDisconnected = f.status == FriendStatus::DISCONNECTED;
                const auto dot = r::Vector2{bounds.x + pad + dotR, centerY};
                if (isOnline) {
                    smooth::fillCircle(dot, dotR, greenColor());
                } else if (isDisconnected) {
                    const auto color = yellowColor();
                    const auto halfSlash = dotR * 0.5f;
                    smooth::ring(dot, dotR - 1.5f, dotR, color);
                    smooth::line(
                        {dot.x - halfSlash, dot.y + halfSlash}, {dot.x + halfSlash, dot.y - halfSlash}, 1.5f, color);
                } else {
                    smooth::ring(dot, dotR - 0.5f, dotR + 0.5f, mutedTextColor(LABEL));
                }
                drawRowAvatar(f, centerY, not isOnline, rowFill);
                const auto isInViewerParty = ctx().isLivePlayer(f.id);
                // a friend who isn't solo is shown with how many their party has: with a friend or with a stranger
                const auto isInParty
                    = f.partySize > 1 and not isInViewerParty and (f.partyId == 0 or f.partyId != panel.viewerTableId);
                const auto botCount = isInViewerParty ? ownBotCount : f.partyBotCount;
                const auto pending = panel.invited.find(f.id);
                const auto isPending = pending != std::end(panel.invited);
                const auto showsRemoval = not isInViewerParty and not isPending;
                if (showsRemoval) { drawRemoveFriendButton(secondButton, rowFill, f.id, now, isHovered); }
                auto isRowAction = false;
                const auto isReachable = isOnline and not isInViewerParty;
                const auto showsAction = isPending or isReachable;
                if (panel.friendToRemove != f.id and (showsAction or panel.inviteMotion.contains(f.id))) {
                    // Pending uses its original direction even if the friend moves into or out of a party.
                    // A friend who plays against bots is invited: accepting ends that game.
                    const auto asksToJoin = isInParty and not f.isInPractice;
                    const auto newKind = asksToJoin ? PartyInviteKind::JOIN_REQUEST : PartyInviteKind::INVITE;
                    const auto action = isPending ? pending->second : FriendsPanel::PartyAction{.kind = newKind};
                    const auto friendMax = f.partyBotCount > 0 ? MinPlayers : MaxPlayers;
                    const auto canSend = isReachable
                        and action.kind == newKind
                        and (asksToJoin ? isSolo and f.partySize < static_cast<int>(friendMax) : canInvite);
                    const auto pointsAtRow = isHovered and not guiControlExclusiveMode;
                    const auto rowArea = r::Rectangle{bounds.x, rowTop, rowHitRight - bounds.x, rowH};
                    const auto removal = showsRemoval ? std::optional{secondButton} : std::nullopt;
                    isRowAction = drawPartyInviteButton(
                        button,
                        rowArea,
                        removal,
                        rowFill,
                        f.id,
                        action,
                        now,
                        pointsAtRow,
                        showsAction,
                        canSend,
                        isPending);
                }
                // Sending or withdrawing above can change the label in the same frame.
                const auto showsPending = panel.friendToRemove != f.id and panel.invited.contains(f.id);
                const auto pendingX = pendingLeft(button);
                const auto nameRight = showsPending ? std::min(secondButton.x, pendingX) : secondButton.x;
                if (showsPending) { drawPending(pendingX, centerY, rowFill); }
                const auto name = std::string{f.name};
                const auto nameW = nameRight - nameX - pad * 0.5f;
                const auto identityLeft = textX - pad * 0.5f;
                // the tooltip of the invitation, when the row is one, rather than the status
                const auto isIdentityHovered = not isRowAction
                    and isMouse
                    and mousePos.CheckCollision({identityLeft, rowTop, nameX + nameW - identityLeft, rowH});
                // the name over a smaller line of the status, both shrunk rather than cut to fit
                const auto drawNameAndStatus =
                    [&](const std::string& status, const r::Color nameColor, const r::Color statusColor) {
                        const auto& font = ctx().fontS;
                        const auto nameSize = ctx().fontSizeS();
                        const auto statusSize = nameSize * 0.85f;
                        const auto nameBounds = font.MeasureText(name, nameSize, FontSpacing);
                        const auto statusBounds = font.MeasureText(status, statusSize, FontSpacing);
                        const auto inset = getStyle(LABEL, BORDER_WIDTH) + getStyle(LABEL, TEXT_PADDING);
                        const auto left = nameX + inset;
                        const auto textW = nameW - inset;
                        const auto nameScale = nameBounds.x > textW ? textW / nameBounds.x : 1.f;
                        const auto statusScale = statusBounds.x > textW ? textW / statusBounds.x : 1.f;
                        const auto nameH = nameBounds.y * nameScale;
                        const auto statusH = statusBounds.y * statusScale;
                        static constexpr auto lineGap = 2.f;
                        const auto nameY = centerY - (nameH + statusH + lineGap) * 0.5f;
                        const auto statusY = nameY + nameH + lineGap;
                        font.DrawText(name, {left, nameY}, nameSize * nameScale, FontSpacing * nameScale, nameColor);
                        font.DrawText(
                            status, {left, statusY}, statusSize * statusScale, FontSpacing * statusScale, statusColor);
                    };
                if (isDisconnected) {
                    if (isIdentityHovered) { ctx().tooltip = ctx().localizeText(GameText::TooltipFriendDisconnected); }
                    GuiLabel({nameX, rowTop, nameW, rowH * 0.5f}, name.c_str());
                    const auto status = ctx().localizeText(GameText::Connecting);
                    const auto size = ctx().fontSizeS() * 0.85f;
                    const auto statusW = ctx().fontS.MeasureText(status, size, FontSpacing).x;
                    const auto scale = std::min(1.f, nameW / statusW);
                    ctx().fontS.DrawText(
                        status, {nameX, centerY + 1.f}, size * scale, FontSpacing * scale, mutedTextColor(LABEL));
                } else if (not isOnline) {
                    const auto age = f.lastSeenAgo ? formatFriendLastSeen(*f.lastSeenAgo)
                                                   : ctx().localizeText(GameText::LastSeenNever);
                    if (isIdentityHovered) { ctx().tooltip = ctx().localizeText(GameText::TooltipFriendOffline); }
                    const auto color = mutedTextColor(LABEL);
                    drawNameAndStatus(age, color, color);
                } else if ((isInViewerParty or isInParty) and botCount > 0) {
                    const auto size = isInViewerParty ? static_cast<int>(std::size(ctx().players)) : f.partySize;
                    const auto status = fmt::format(
                        fmt::runtime(
                            ctx().localizeText(
                                botCount == 1 ? GameText::FriendInPartyWithOneBot : GameText::FriendInPartyWithBots)),
                        size,
                        MinPlayers);
                    if (isIdentityHovered) { ctx().tooltip = status; }
                    drawNameAndStatus(
                        status,
                        getGuiColor(LABEL, TEXT_COLOR_NORMAL),
                        isInViewerParty ? ownOutlineColor : mutedTextColor(LABEL, rowFill));
                } else if (isInViewerParty) {
                    if (isIdentityHovered) { ctx().tooltip = ctx().localizeText(GameText::TooltipFriendInYourParty); }
                    drawNameAndStatus(
                        ctx().localizeText(GameText::FriendInYourParty),
                        getGuiColor(LABEL, TEXT_COLOR_NORMAL),
                        ownOutlineColor);
                } else if (isInParty) {
                    if (isIdentityHovered) { ctx().tooltip = ctx().localizeText(GameText::TooltipFriendInParty); }
                    const auto friendMax = f.partyBotCount > 0 ? MinPlayers : MaxPlayers;
                    drawNameAndStatus(
                        fmt::format(fmt::runtime(ctx().localizeText(GameText::FriendInParty)), f.partySize, friendMax),
                        getGuiColor(LABEL, TEXT_COLOR_NORMAL),
                        mutedTextColor(LABEL, rowFill));
                } else {
                    if (isIdentityHovered) { ctx().tooltip = ctx().localizeText(GameText::TooltipFriendOnline); }
                    GuiLabel({nameX, rowTop, nameW, rowH}, name.c_str());
                }
                break;
            }
            }
        }
        drawPartyOutlines();
    });
    // Declining or withdrawing erases the request; finish using the row indices first.
    if (decline) {
        sendFriendRequestReply(*decline, false);
        panel.declineMotion.erase(*decline);
    }
    if (withdraw and sendCancelFriendRequest(*withdraw)) { panel.withdrawMotion.erase(*withdraw); }
    // A row that scrolled out is gone, not an animation on whatever now occupies its screen position.
    std::erase_if(panel.inviteMotion, [](const auto& entry) { return not entry.second.isDrawn; });
    std::erase_if(panel.removeMotion, [](const auto& entry) { return not entry.second.isDrawn; });
    std::erase_if(panel.declineMotion, [](const auto& entry) { return not entry.second.isDrawn; });
    std::erase_if(panel.withdrawMotion, [](const auto& entry) { return not entry.second.isDrawn; });
    if (panel.invitePress and not panel.inviteMotion.contains(panel.invitePress->id)) {
        panel.invitePress->isArmed = false;
    }
    if (panel.removePress and not panel.removeMotion.contains(panel.removePress->id)) {
        panel.removePress->isArmed = false;
    }
    if (panel.requestPress
        and not panel.requestMotions(panel.requestPress->relation).contains(panel.requestPress->id)) {
        panel.requestPress->isArmed = false;
    }
    if (not IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
        panel.invitePress.reset();
        panel.removePress.reset();
        panel.requestPress.reset();
    }
}

// Where the confirmation of REMOVE FRIEND opens (before fitting its text), then where the player moves it
[[nodiscard]] auto removeFriendRect() -> r::Rectangle
{
    auto rect = lobbyPopUpRect();
    const auto pos = ctx().friendsPanel.removeConfirmation.windowBoxPos;
    rect.x = pos.x;
    rect.y = pos.y;
    return rect;
}

auto drawRemoveFriendConfirmation() -> void
{
    auto& panel = ctx().friendsPanel;
    if (not panel.friendToRemove) { return; }
    const auto target = rng::find(panel.friends, *panel.friendToRemove, &FriendEntry::id);
    if (not ctx().isLoggedIn
        or ctx().isGameStarted
        or target == std::end(panel.friends)
        or ctx().players.contains(*panel.friendToRemove)) {
        panel.friendToRemove.reset();
        return;
    }
    const auto buttons
        = fmt::format("{};{}", ctx().localizeText(GameText::RemoveButton), ctx().localizeText(GameText::CancelButton));
    const auto clicked = withGuiFont(ctx().fontS, [&] {
        return drawNoticeMessageBox(
            WindowId::RemoveFriend,
            removeFriendRect(),
            GameText::RemoveFriendTitle,
            PlayerNoticeText{GameText::ConfirmRemoveFriend, target->name},
            buttons,
            RemoveFriendIcon);
    });
    if (clicked == PREF_NO_CLICK) { return; }
    if (clicked == PREF_OK_CLICK) { sendRemoveFriend(*panel.friendToRemove); }
    panel.friendToRemove.reset();
}

// The results show the name and the beginning of the ID. The + sends a request and turns into × on hover while
// waiting for a reply; ✓ accepts an incoming request. If they are already friends, only the status is shown.
auto drawFindFriendsWindow() -> void
{
    auto& window = ctx().findFriendsWindow;
    if (not window.isVisible) { return; }
    if (not ctx().isLoggedIn or ctx().isGameStarted) {
        window.hide();
        return;
    }
    // the keys are of the window on top that takes them, the mouse of the one under it; Escape closes it (see
    // `windowTable`)
    const auto hasKeys = hasKeyboard(WindowId::FindFriends);
    const auto isMouse = ownsMouse(WindowId::FindFriends);
    static constexpr auto pad = layout::Pad;
    static constexpr auto fieldH = layout::ControlH;
    static constexpr auto rowH = layout::ControlH;
    static constexpr auto buttonS = layout::CompactH;
    const auto fontSize = ctx().fontSizeS();
    const auto lineH = ctx().fontS.MeasureText("Ag", fontSize, FontSpacing).y;
    const auto now = ctx().window.GetTime();
    const auto edit = std::invoke([&] {
        if (not hasKeys) { return TextEdit{}; }
        return editTextField(window.query, false, asciiCharacters(MaxSearchQueryLength));
    });
    if (edit.isChanged) {
        window.typedAt = now;
        window.isQueryChanged = true;
    }
    // a query too short to be sent finds nothing
    const auto trimmed = std::invoke([&] {
        auto text = std::string_view{window.query.text};
        while (not std::empty(text) and text.front() == ' ') { text.remove_prefix(1); }
        while (not std::empty(text) and text.back() == ' ') { text.remove_suffix(1); }
        return text;
    });
    const auto isEnter = edit.formKey == KeyInput::Kind::Enter;
    if (isEnter or (window.isQueryChanged and now - window.typedAt >= FindFriendsWindow::SearchDelay)) {
        window.isQueryChanged = false;
        window.results.reset();
        window.firstRow = 0;
        window.clearRequestMotion();
        if (std::size(trimmed) >= MinSearchIdLength) {
            if (isEnter) { playSound(UiSound::Press); }
            window.sentQuery = window.query.text;
            sendSearchUsers(window.query.text);
        } else {
            window.sentQuery.clear();
        }
    }
    // what the window shows under the field: the hint (what to type, and where a friend finds it: SETTINGS →
    // PROFILE), why nothing is found, or what is
    const auto hint = std::invoke([&] {
        if (std::size(trimmed) < MinSearchIdLength) { return GameText::SearchRules; }
        if (window.isQueryChanged or not window.results) { return GameText::Searching; }
        if (std::empty(*window.results)) { return GameText::NoPlayersFound; }
        return GameText::None;
    });
    static constexpr auto hintGap = layout::LineGap;
    const auto rulesH = lineH * 3.f + hintGap * 2.f;
    const auto listH = rowH * static_cast<float>(FindFriendsWindow::MaxRows);
    // the window is as tall whatever it shows: what is shown is in the middle of the space under the field
    const auto contentH = std::max(rulesH, listH);
    const auto height = roundedWindowUi::HeaderH + pad + fieldH + layout::Gap + contentH + pad;
    // first over the players of the lobby and just above their buttons (FIND MATCH, PLAY), which stay clear; then where
    // the player moves it by its title bar
    const auto width = LoginWindowWidth;
    if (not std::exchange(window.isPlaced, true)) { window.windowBoxPos = formPos(width, height); }
    window.windowBoxW = width;
    const auto box = r::Rectangle{window.windowBoxPos, r::Vector2{width, height}};
    window.windowBox = box;
    const auto inner = r::Rectangle{box.x + pad, box.y, box.width - pad * 2.f, box.height};
    const auto closeButton
        = window.requestPress ? roundedWindowUi::CloseButton::Disabled : roundedWindowUi::CloseButton::Enabled;
    if (roundedWindowUi::drawChrome(
            WindowId::FindFriends, box, GameText::FindFriendsTitle, HandshakeIcon, closeButton)) {
        window.hide();
        return;
    }
    auto y = box.y + roundedWindowUi::HeaderH + pad;
    drawInputField(
        {inner.x, y, inner.width, fieldH},
        window.query,
        false,
        hasKeys,
        GameText::FriendIdLabel,
        {.window = WindowId::FindFriends,
         .kind = TextFieldKind::Identifier,
         .enterKey = EnterKeyKind::Search,
         .maxLength = MaxSearchQueryLength});
    y += fieldH + layout::Gap;
    if (hint == GameText::SearchRules) {
        y += (contentH - rulesH) * 0.5f;
        drawLoginHint({inner.x, y, inner.width, lineH * 2.f + hintGap}, LoginHint{hint}, GameText::SearchRulesWhere);
        const auto path = fmt::format(
            "{} → {}", ctx().localizeText(GameText::Settings), ctx().localizeText(GameText::ProfileButton));
        const auto pathW = ctx().fontS.MeasureText(path, fontSize, FontSpacing).x;
        ctx().fontS.DrawText(
            path,
            {inner.x + (inner.width - pathW) * 0.5f, y + (lineH + hintGap) * 2.f},
            fontSize,
            FontSpacing,
            mutedTextColor(TEXTBOX));
    }
    if (hint != GameText::None) {
        window.clearRequestMotion();
        if (hint != GameText::SearchRules) { drawLoginHint({inner.x, y, inner.width, contentH}, LoginHint{hint}); }
        return;
    }
    y += (contentH - listH) * 0.5f;
    const auto& results = *window.results;
    const auto list = r::Rectangle{inner.x, y, inner.width, listH};
    const auto maxFirstRow = std::size(results) - std::min(std::size(results), FindFriendsWindow::MaxRows);
    const auto mousePos = r::Mouse::GetPosition();
    const auto oldFirstRow = window.firstRow;
    if (const auto wheel = r::Mouse::GetWheelMove(); isMouse and wheel != 0.f and mousePos.CheckCollision(list)) {
        const auto row = static_cast<std::ptrdiff_t>(window.firstRow) - (wheel > 0.f ? 1 : -1);
        window.firstRow = static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, row));
    }
    window.firstRow = std::min(window.firstRow, maxFirstRow);
    if (window.firstRow != oldFirstRow) { window.clearRequestMotion(); }
    for (auto& [id, motion] : window.requestMotion) { motion.isDrawn = false; }
    // the pictures before the names: the names are in line when some have one
    static constexpr auto avatarS = layout::CompactH;
    const auto hasAvatars = rng::any_of(results, [](const FoundUserEntry& user) { return user.avatarVersion != 0; });
    const auto nameX = list.x + (hasAvatars ? avatarS + pad * 0.4f : 0.f);
    withGuiFont(ctx().fontS, [&] {
        for (auto i = 0uz; i < std::min(std::size(results), FindFriendsWindow::MaxRows); ++i) {
            const auto user = results[window.firstRow + i]; // a copy: a button may change what is shown
            const auto rowTop = list.y + rowH * static_cast<float>(i);
            const auto centerY = rowTop + rowH * 0.5f;
            const auto button = r::Rectangle{list.x + list.width - buttonS, centerY - buttonS * 0.5f, buttonS, buttonS};
            if (const auto* picture = avatarOf(user.id, user.avatarVersion)) {
                drawAvatar(*picture, {list.x, centerY - avatarS * 0.5f, avatarS, avatarS});
            }
            const auto nameW = ctx().fontS.MeasureText(user.name, fontSize, FontSpacing).x;
            GuiLabel({nameX, rowTop, nameW + 4.f, rowH}, user.name.c_str());
            const auto idPrefix = user.id.substr(0, ShortPlayerIdLength);
            withGuiState(STATE_DISABLED, true, [&] {
                GuiLabel({nameX + nameW + pad, rowTop, button.x - nameX - nameW - pad * 2.f, rowH}, idPrefix.c_str());
            });
            const auto relation = ctx().friendsPanel.hasSnapshot ? relationTo(user.id) : user.relation;
            const auto isEnabled = ctx().ws != 0 and GuiGetState() != STATE_DISABLED;
            const auto pointsAtButton = relation != UserRelation::RELATION_FRIEND
                and isMouse
                and isEnabled
                and not GuiIsLocked()
                and not guiControlExclusiveMode
                and mousePos.CheckCollision(button);
            const auto isArmed = trackFriendRequestPress(window.requestPress, user.id, relation, pointsAtButton);
            const auto isClicked = isArmed and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON);
            const auto drawStatus = [&](const GameText text, const float right) {
                const auto status = ctx().localizeText(text);
                const auto statusW = ctx().fontS.MeasureText(status, fontSize, FontSpacing).x;
                withGuiState(STATE_DISABLED, true, [&] {
                    GuiLabel({right - statusW - 2.f, rowTop, statusW + 4.f, rowH}, status.c_str());
                });
            };
            if (relation == UserRelation::RELATION_FRIEND) {
                drawStatus(GameText::FriendMark, list.x + list.width);
            } else if (relation == UserRelation::RELATION_REQUEST_RECEIVED) {
                if (drawAcceptFriendRequestButton(button, isMouse) and isClicked) {
                    playSound(UiSound::Confirm);
                    sendFriendRequestReply(user.id, true);
                }
            } else {
                const auto wasPending = relation == UserRelation::RELATION_REQUEST_SENT;
                auto pending = wasPending;
                if (isClicked) {
                    playSound(wasPending ? UiSound::Cancel : UiSound::Send);
                    if (wasPending) {
                        if (sendCancelFriendRequest(user.id)) { pending = false; }
                    } else if (sendFriendRequest(user.id, user.name)) {
                        pending = true;
                    }
                }
                if (pending) { drawStatus(GameText::Pending, button.x - pad * 0.5f); }
                if (pointsAtButton) {
                    ctx().friendsPanel.pointsAtFriendAction = true;
                    ctx().tooltip
                        = ctx().localizeText(pending ? GameText::CancelFriendRequest : GameText::AddToFriends);
                }
                drawFriendAction(
                    window.requestMotion,
                    button,
                    getGuiColor(BACKGROUND_COLOR),
                    user.id,
                    now,
                    invitationActionLook(),
                    {.wasPending = wasPending,
                     .isPending = pending,
                     .isVisible = true,
                     .isHovered = pointsAtButton,
                     .isHeld = isArmed and r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON),
                     .isEnabled = isEnabled,
                     .turns = pending and pointsAtButton});
            }
        }
    });
    std::erase_if(window.requestMotion, [](const auto& entry) { return not entry.second.isDrawn; });
}

// Invitations wait for the lobby, except during a practice game, which accepting one ends, and take precedence over
// notices.
[[nodiscard]] auto isPartyInvitationShown() -> bool
{
    return ctx().isLoggedIn
        and (isPractice() or not ctx().isGameStarted)
        and ctx().lobbyAction != Context::LobbyAction::AddBot
        and not ctx().partyPopUp.invitations.empty();
}

[[nodiscard]] auto isGameLeaveNotice(const GameText title) -> bool
{ return title == GameText::AbandonGameTitle or title == GameText::PracticeLeaveTitle; }

// Only refusals to leave are told at the table; the other notices wait for the lobby.
[[nodiscard]] auto isPartyNoticeShown() -> bool
{
    const auto& notice = ctx().partyPopUp.notice;
    return ctx().isLoggedIn
        and notice.hasText()
        and ctx().window.GetTime() < notice.visibleUntil
        and isGameLeaveNotice(notice.title) == ctx().isGameStarted
        and not isPartyInvitationShown();
}

[[nodiscard]] auto partyPopUpItem() -> std::uint64_t
{
    const auto& popUp = ctx().partyPopUp;
    if (isPartyInvitationShown()) { return popUp.invitations.front().itemId; }
    return isPartyNoticeShown() ? popUp.notice.itemId : 0;
}

auto drawPartyPopUpMessage(
    const PartyNoticeText& message, const std::string& buttons, const GameText titleText = GameText::PARTY) -> int
{
    auto rect = ctx().isGameStarted ? tableMessageBoxRect() : lobbyPopUpRect();
    if (titleText == GameText::PARTY) {
        auto& popUp = ctx().partyPopUp;
        if (not std::exchange(popUp.isPlaced, true)) { popUp.windowBoxPos = r::Vector2{rect.x, rect.y}; }
        rect.x = popUp.windowBoxPos.x;
        rect.y = popUp.windowBoxPos.y;
    }
    const auto icon = titleText == GameText::AbandonGameTitle ? AbandonGameIcon : HandshakeIcon;
    return withGuiFont(ctx().fontS, [&] {
        return drawNoticeMessageBox(WindowId::PartyPopUp, rect, titleText, message, buttons, icon);
    });
}

// A friend invites the player to their party: the player accepts or declines
auto drawPartyInvitePopUp() -> void
{
    auto& popUp = ctx().partyPopUp;
    auto& invitations = popUp.invitations;
    const auto& [fromId, fromName, kind, joinRequestId, itemId] = invitations.front();
    const auto isJoinRequest = kind == PartyInviteKind::JOIN_REQUEST;
    const auto inviteText = isPractice() ? GameText::InvitesYouToPartyFromPractice : GameText::InvitesYouToParty;
    const auto message = PlayerNoticeText{isJoinRequest ? GameText::AsksToJoinParty : inviteText, fromName};
    const auto buttons
        = fmt::format("{};{}", ctx().localizeText(GameText::ACCEPT), ctx().localizeText(GameText::DECLINE));
    const auto clicked = drawPartyPopUpMessage(message, buttons);
    if (clicked == PREF_NO_CLICK) {
        popUp.drawnItem = itemId;
        return;
    }
    // the first button accepts; the second one and the cross of the window decline
    const auto isAccepted = clicked == PREF_OK_CLICK;
    if (isJoinRequest and isAccepted) {
        // the friend who has asked is let in by an invitation, which their side accepts by itself
        sendPartyInvite(fromId, PartyInviteKind::JOIN_ACCEPTED, joinRequestId);
    } else {
        sendPartyInviteReply(
            fromId, isAccepted ? PartyInviteState::INVITE_ACCEPTED : PartyInviteState::INVITE_DECLINED, joinRequestId);
    }
    invitations.pop_front();
}

auto drawPartyPopUp() -> void
{
    auto& popUp = ctx().partyPopUp;
    popUp.drawnItem = 0;
    auto& notice = popUp.notice;
    if (not ctx().isLoggedIn) {
        popUp.invitations.clear();
        notice.clear();
        return;
    }
    if (notice.hasText()
        and (ctx().window.GetTime() >= notice.visibleUntil or (isGameLeaveNotice(notice.title) and not ctx().isGameStarted))) {
        notice.clear();
    }
    // Draw only one item: a release on the last invitation must not also click the notice behind it.
    if (isPartyInvitationShown()) {
        drawPartyInvitePopUp();
        return;
    }
    if (not isPartyNoticeShown()) { return; }
    const auto buttons = ctx().localizeText(GameText::Ok);
    const auto clicked = drawPartyPopUpMessage(notice.text, buttons, notice.title);
    if (clicked == PREF_NO_CLICK) {
        popUp.drawnItem = notice.itemId;
    } else {
        notice.clear();
    }
}

[[nodiscard]] auto isCardPlayable(const std::list<const Card*>& hand, const CardNameView clickedCardName) -> bool
{
    const auto clickedSuit = cardSuit(clickedCardName);
    const auto trump = getTrump(ctx().bidding.bid);
    const auto hasSuit = [&](const std::string_view suit) {
        return rng::any_of(hand, [&](const CardNameView name) { return cardSuit(name) == suit; }, &Card::name);
    };
    // first card in the trick: any card is allowed
    if (std::empty(ctx().cardsOnTable) and not ctx().passGameTalon.exists()) { return true; }
    if (clickedSuit == ctx().leadSuit) { return true; } // follows lead suit
    if (hasSuit(ctx().leadSuit)) { return false; } // must follow lead suit
    if (clickedSuit == trump) { return true; } //  no lead suit cards, playing trump
    if (hasSuit(trump)) { return false; } // // must play trump if you have it
    return true; // no lead or trump suit cards, free to play
}

[[nodiscard]] auto tintForCard(const bool canPlay) -> r::Color
{
    static const auto lightGray = r::Color{150, 150, 150, 255};
    return canPlay ? r::Color::White() : lightGray;
}

auto drawCardShineEffect(const Card& card, const bool isHovered, const r::Vector2& cardPosition, const r::Color tint)
    -> void
{
    auto& cardShineShader = ctx().cardShineShader;
    if (not isHovered or not cardShineShader.isLoaded) {
        if (cardShineShader.hoveredCard == &card) { cardShineShader.hoveredCard = nullptr; }
        drawFace(card.faceTexture(), cardPosition, tint);
        return;
    }
    const auto now = ctx().window.GetTime();
    if (cardShineShader.hoveredCard != &card) {
        cardShineShader.hoveredCard = &card;
        cardShineShader.hoverStartTime = now;
    }
    const auto elapsed = static_cast<float>(std::fmod(now - cardShineShader.hoverStartTime, 1000.0));
    drawCardShineEffect(card, cardPosition, tint, elapsed);
}

auto drawHandTurnAura(const r::Rectangle& cardsRect) -> void
{
    using namespace handTurnAura;
    if (isOfferPending() or ctx().isDealFinished) { return; };
    static constexpr auto roundness = 0.08f;
    static constexpr auto glowInset = 8.f;
    static constexpr auto speed = 2.6f;
    static constexpr auto minCornerLength = CardWidth * 0.18f;

    const auto time = static_cast<float>(ctx().window.GetTime());
    const auto pulse = 0.5f + 0.5f * std::sin(time * speed);
    const auto breath = pulse;
    const auto glowRect = cardsRect + glowInset;
    const auto frameRect = cardsRect + (FrameInset + breath * FramePulse);
    const auto baseColor = getGuiColor(BORDER_COLOR_NORMAL);
    const auto accentColor = getGuiColor(BORDER_COLOR_NORMAL);

    smooth::fillRoundedRectangle(glowRect, roundness, baseColor.Alpha(0.07f + breath * 0.05f));
    smooth::fillRoundedRectangle(glowRect + 10.f, roundness, baseColor.Alpha(0.025f + breath * 0.025f));
    smooth::strokeRoundedRectangle(frameRect, roundness, FrameThickness, baseColor.Alpha(0.12f + breath * 0.10f));

    const auto cornerLength
        = std::min(std::min(frameRect.width, frameRect.height) * (0.16f + breath * 0.06f), CardWidth * 0.62f);
    const auto bracketColor = accentColor;
    const auto left = frameRect.x;
    const auto right = frameRect.x + frameRect.width;
    const auto top = frameRect.y;
    const auto bottom = frameRect.y + frameRect.height;
    const auto drawBracket = [&](const r::Vector2 corner, const float dirX, const float dirY) {
        const auto horizontal = r::Vector2{corner.x + dirX * std::max(cornerLength, minCornerLength), corner.y};
        const auto vertical = r::Vector2{corner.x, corner.y + dirY * std::max(cornerLength, minCornerLength)};
        DrawLineEx(corner, horizontal, CornerThickness, bracketColor);
        DrawLineEx(corner, vertical, CornerThickness, bracketColor);
        smooth::fillCircle(corner, CornerThickness * 0.42f, accentColor);
    };
    drawBracket({left, top}, 1.f, 1.f);
    drawBracket({right, top}, -1.f, 1.f);
    drawBracket({left, bottom}, 1.f, -1.f);
    drawBracket({right, bottom}, -1.f, -1.f);
}

auto drawOddsPill(
    const std::string& text,
    r::Vector2 center,
    float fontSize,
    bool best,
    float padY = 5.f,
    float maxWidth = std::numeric_limits<float>::infinity()) -> void;
auto drawOddsCaption(GameText textId, r::Vector2 center, float fontSize = 0.f, float padY = 5.f) -> void;
auto drawDecisionOddsStatus(r::Vector2 center, float fontSize, float padY = 5.f) -> void;
[[nodiscard]] auto oddsAboveCardsPos() -> r::Vector2;
auto drawTalonOddsSummary(const DecisionOddsState& odds) -> void;
auto drawDecisionOddsStatusAboveCards() -> void;

struct OddsReasons {
    std::map<GameText, std::string> groups;

    auto add(const DecisionOddsOptionState& option, const std::string_view label) -> void
    {
        if (not option.best) { return; }
        const auto reason = oddsReasonText(option.reason);
        auto& labels = groups[reason];
        // Keep track of unexplained highlights so a known reason isn't presented as applying to them too.
        if (reason == GameText::None) { return; }
        if (not labels.empty()) { labels += ", "; }
        labels += label;
    }
};

auto drawOddsSummary(GameText caption, const OddsReasons& reasons, r::Vector2 center) -> void;

[[nodiscard]] auto oddsCardLabel(const CardNameView name) -> std::string
{
    const auto rank = cardRank(name);
    const auto suit = cardSuit(name);
    const auto rankLabel = rank == PREF_JACK ? "J"
        : rank == PREF_QUEEN                 ? "Q"
        : rank == PREF_KING                  ? "K"
        : rank == PREF_ACE                   ? "A"
                                             : std::string_view{rank};
    const auto suitLabel = suit == PREF_SPADES ? SpadeSign
        : suit == PREF_CLUBS                   ? ClubSign
        : suit == PREF_DIAMONDS                ? DiamondSign
                                               : HeartSign;
    return fmt::format("{}{}", rankLabel, suitLabel);
}

[[nodiscard]] auto canShowPlayDecisionOdds(const Player& player) -> bool
{
    return ctx().stage == GameStage::PLAYING
        and player.id == ctx().turnPlayerId
        and ((isMyTurn() and not isSomeonePlayingOnMyBehalf()) or isMyTurnOnBehalfOfSomeone())
        and not player.hand.empty()
        and not ctx().bidding.isVisible
        and not ctx().cardsOnTable.contains(player.id)
        and not ctx().gameInput.cardPlay
        and not ctx().isGameFreezed
        and not ctx().isGameOver
        and not gameActionBlocked()
        and not isInitialDealAnimating()
        and not isOfferPending();
}

[[nodiscard]] auto isTalonTurnReady() -> bool
{
    return ctx().stage == GameStage::TALON_PICKING
        and isMyTurn()
        and not ctx().turnActionSeen
        and not ctx().isGameFreezed
        and not ctx().isGameOver
        and not gameActionBlocked()
        and not isInitialDealAnimating()
        and ctx().pendingTalonReveal.empty()
        and not isTalonTransferAnimating();
}

[[nodiscard]] auto isTalonChoiceReady() -> bool
{ return isTalonTurnReady() and not ctx().bidding.isVisible; }

[[nodiscard]] auto canShowTalonDiscardOdds() -> bool
{ return isTalonChoiceReady() and not ctx().talonDiscardPopUp.isVisible; }

[[nodiscard]] auto isDownThreeOffered() -> bool
{ return ctx().stage == GameStage::TALON_PICKING and isMyTurn() and not isDealer(ctx().myPlayerId) and not isMiser(); }

[[nodiscard]] auto canChooseDownThree() -> bool
{
    return isDownThreeOffered()
        and isTalonTurnReady()
        and not gameActionReleaseBlocked()
        and (ctx().discardedTalon.size() < 2U or ctx().bidding.isVisible);
}

auto drawCards(const r::Vector2 pos, Player& player, const Shift shift, const float cardGap) -> void
{
    using enum Shift;
    const auto horizontal = hasShift(shift, Horizont);
    const auto isMyHand = ctx().myPlayerId == player.id;
    const auto isTheirHand = ctx().myPlayer().playsOnBehalfOf == player.id;
    const auto isRightTurn = (isMyHand and isMyTurn() and not isSomeonePlayingOnMyBehalf())
        or (isTheirHand and isMyTurnOnBehalfOfSomeone());
    const auto canInteract = not ctx().isGameFreezed
        and not gameActionBlocked()
        and not ctx().gameInput.cardPlay
        and not(isPractice() and isOfferPending());
    if (isRightTurn
        and ctx().stage == GameStage::PLAYING
        and not std::empty(player.hand)
        and canInteract
        and not ctx().bidding.isVisible
        and not ctx().cardsOnTable.contains(player.id)) {
        const auto handSize = static_cast<float>(std::size(player.hand));
        const auto cardsRect = horizontal
            ? r::Rectangle{pos.x, pos.y, (handSize - 1.f) * cardGap + CardWidth, CardHeight}
            : r::Rectangle{pos.x, pos.y, CardWidth, (handSize - 1.f) * cardGap + CardHeight};
        drawHandTurnAura(cardsRect);
    }
    const auto mousePos = r::Mouse::GetPosition();
    const auto toPos = [&](const auto i, const float offset = 0.f) {
        return horizontal ? r::Vector2{pos.x + static_cast<float>(i) * cardGap, pos.y + offset}
                          : r::Vector2{pos.x + offset, pos.y + static_cast<float>(i) * cardGap};
    };
    const auto hoveredIndex = std::invoke([&] {
        if (not sceneOwnsMouse()) { return -1; } // the mouse is over a window
        auto reversed = rv::iota(0, std::ssize(player.hand)) | rv::reverse;
        const auto it = rng::find_if(reversed, [&](const auto i) {
            const auto card = toPos(i);
            return mousePos.CheckCollision({card.x, card.y, CardWidth, CardHeight});
        });
        return it == rng::end(reversed) ? -1 : *it;
    });
    const auto* odds = ((isMyHand and canShowTalonDiscardOdds()) or canShowPlayDecisionOdds(player))
        ? activeDecisionOdds()
        : nullptr;
    for (auto&& [i, card] : player.hand | rv::enumerate) {
        const auto isCardPlayable = pref::isCardPlayable(player.hand, card->name);
        const auto isTalonPicking = ctx().stage == GameStage::TALON_PICKING;
        const auto isTalonRevealPending
            = isMyHand and isTalonPicking and (not std::empty(ctx().pendingTalonReveal) or isTalonTransferAnimating());
        const auto isSelectedForTalon = isMyHand and isTalonPicking and isTalonDiscardSelected(card->name);
        const auto isTalonSelectionLocked = isMyHand
            and isTalonPicking
            and ctx().talonDiscardPopUp.isVisible
            and (std::size(ctx().discardedTalon) == 2);
        const auto isHovered = (canInteract and isRightTurn)
            and not isOfferPending()
            and not isTalonRevealPending
            and (ctx().stage == GameStage::PLAYING or ctx().stage == GameStage::TALON_PICKING)
            and not ctx().bidding.isVisible
            and isCardPlayable
            and (not isTalonSelectionLocked or isSelectedForTalon)
            and static_cast<int>(i) == hoveredIndex;
        static constexpr auto Offset = CardHeight / 10.f;
        const auto offset = (isHovered or isSelectedForTalon) ? (hasShift(shift, Positive) ? Offset : -Offset) : 0.f;
        const auto cardPosition = toPos(i, offset);
        ctx().cardPositions[card->name] = cardPosition;
        const auto shouldTintForPlayability = canInteract
            and isRightTurn
            and ctx().stage == GameStage::PLAYING
            and not ctx().cardsOnTable.contains(player.id);
        const auto useWhiteTint = isTalonSelectionLocked ? isSelectedForTalon
            : shouldTintForPlayability                   ? isCardPlayable
                                                         : true;
        drawCardShineEffect(*card, isHovered, cardPosition, tintForCard(useWhiteTint));
    }
    if (odds) {
        auto reasons = OddsReasons{};
        for (auto&& [i, card] : player.hand | rv::enumerate) {
            const auto cardPosition = ctx().cardPositions[card->name];
            const auto exposedW = (static_cast<std::size_t>(i) + 1U == std::size(player.hand))
                ? CardWidth
                : std::min(CardWidth, cardGap);
            if (ctx().stage == GameStage::TALON_PICKING and rng::contains(odds->recommendedDiscard, card->name)) {
                drawOddsPill(
                    CheckMark,
                    {cardPosition.x + exposedW * 0.5f, cardPosition.y - 20.f},
                    ctx().fontSizeS() * 0.85f,
                    true);
            }
            if (ctx().stage == GameStage::PLAYING and pref::isCardPlayable(player.hand, card->name)) {
                if (const auto* opt = findDecisionOddsOption(*odds, card->name)) {
                    if (opt->best) { reasons.add(*opt, oddsCardLabel(card->name)); }
                    const auto pillFont = ctx().fontSizeS() * 0.82f;
                    const auto label = fmt::format("{}%", opt->percent);
                    if (horizontal) {
                        drawOddsPill(
                            label,
                            {cardPosition.x + exposedW * 0.5f, cardPosition.y - 20.f},
                            pillFont,
                            opt->best,
                            5.f,
                            exposedW - 6.f);
                    } else {
                        const auto pillX
                            = hasShift(shift, Positive) ? cardPosition.x + CardWidth + 40.f : cardPosition.x - 40.f;
                        drawOddsPill(label, {pillX, cardPosition.y + 24.f}, pillFont, opt->best);
                    }
                }
            }
        }
        // The same central row anchors the explanation when the playable hand is at the side.
        if (ctx().stage == GameStage::PLAYING) {
            drawOddsSummary(oddsMeasureText(odds->measure), reasons, oddsAboveCardsPos());
        }
    }
}

auto drawBackCards(const int cardCount, const r::Vector2& pos, const float cardGap, const bool horizontal = false)
    -> void
{
    for (auto i = 0; i < cardCount; ++i) {
        const auto cardPos = horizontal ? r::Vector2{pos.x + static_cast<float>(i) * cardGap, pos.y}
                                        : r::Vector2{pos.x, pos.y + static_cast<float>(i) * cardGap};
        drawBackCard({cardPos.x, cardPos.y, CardWidth, CardHeight});
    }
}

auto drawCards(const r::Vector2& pos, Player& player, const Shift shift, const int cardCount, const float cardGap)
    -> void
{
    if (cardCount == 0) { return; }
    if (ctx().initialDealAnimations.contains(player.id)) { return; }
    const auto horizontal = hasShift(shift, Shift::Horizont);
    if (std::empty(player.hand)) {
        if (const auto progress = hiddenHandReflowProgress(player.id); progress.has_value()) {
            drawAnimatedHiddenHand(player.id, *progress);
            return;
        }
        drawBackCards(cardCount, pos, cardGap, horizontal);
        return;
    }
    if (const auto progress = visibleHandReflowProgress(player.id); progress.has_value()) {
        drawAnimatedVisibleHandCards(player, *progress);
        return;
    }
    if (const auto progress = handRevealProgress(player.id); progress.has_value()) {
        drawRevealingHand(pos, player, cardGap, *progress, horizontal);
        return;
    }
    drawCards(pos, player, shift, cardGap);
}

[[nodiscard]] auto gameTextAnchor(const r::Vector2 pos, const r::Vector2 size, const Shift shift) -> r::Vector2
{
    using enum Shift;
    const auto sign = hasShift(shift, Negative) ? -1.f : 1.f;
    return hasShift(shift, Horizont) ? r::Vector2{pos.x + sign * (size.x + size.y) * 0.5f, pos.y}
                                     : r::Vector2{pos.x, pos.y + sign * size.y};
}

[[nodiscard]] auto drawGameText(const r::Vector2& pos, const std::string_view gameText, const Shift shift)
    -> std::pair<bool, r::Vector2>
{
    const auto text = std::string{gameText};
    const auto anchor = gameTextAnchor(pos, measureGuiText(text), shift);
    if (std::empty(gameText)) { return {false, anchor}; }
    drawGuiLabelCentered(text, anchor);
    return {true, anchor};
}

[[nodiscard]] constexpr auto playerRingOuterRadius(const float radius) -> float
{ return radius + radius * PlayerRingThickness * PlayerRingOutside; }

[[nodiscard]] constexpr auto playerClockGlowOuterRadius(const float radius, const float pulse) -> float
{ return playerRingOuterRadius(radius) + radius * PlayerRingThickness * (0.4f + 0.8f * pulse); }

// The time control at the table (TimeControl): the ring of the circle of the one who acts is their clock, which
// empties as the time goes; on top of the circle of every player a badge tells their bonus time, and the time of the
// turn beside it while they act.

// The bonus time running: a color of the scheme, apart from the green of the turn, the yellow of a turn
// running out and red (SchemeAccents)
[[nodiscard]] auto bonusColor() -> r::Color
{
    const auto& scheme = ctx().settingsMenu.loadedColorScheme;
    const auto property = std::invoke([&] {
        if (scheme == "amber") { return TEXT_COLOR_FOCUSED; } // white: the colors of the scheme are orange
        if (scheme == "bluish") { return BORDER_COLOR_FOCUSED; } // slate blue
        if (scheme == "cyber") { return BASE_COLOR_FOCUSED; } // cyan, not the orange of the scheme
        if (scheme == "dracula") { return BORDER_COLOR_NORMAL; } // purple
        if (scheme == "genesis") { return BORDER_COLOR_FOCUSED; } // light gray-blue, not the red of the scheme
        if (scheme == "jungle") { return TEXT_COLOR_FOCUSED; } // blue, not the greens of the scheme
        if (scheme == "lavanda") { return BORDER_COLOR_PRESSED; } // light lilac
        return BASE_COLOR_PRESSED; // dark: near white, the scheme has no colors
    });
    return getGuiColor(property);
}

// The tiny digits in a colored clock pill need the stronger of light and dark ink.
[[nodiscard]] auto textColorOn(const r::Color fill) -> r::Color
{
    const auto background = luminance(fill);
    return contrast(1.f, background) > contrast(0.f, background) ? r::Color::White() : r::Color::Black();
}

// The seconds as the clocks show them, m:ss, rounded up: 0:00 only once the time is over
[[nodiscard]] auto clockText(const double seconds) -> std::string
{
    const auto total = static_cast<long>(std::ceil(std::max(0.0, seconds) - 1e-6));
    return fmt::format("{}:{:02}", total / 60, total % 60);
}

// How the clock of a player looks now
struct ClockLook {
    bool isActing{}; // their clock runs (or is held by the pause): the ring is theirs
    bool isBonus{}; // their turn is over, their bonus runs
    bool hasNoBonus{}; // left (NoBonusSeconds), not running
    double turn{};
    double bonus{};
    float fraction{}; // of the ring: of the turn, or of the bonus once it runs
    r::Color color;
    float pulse{}; // 0..1, while the end is near
    bool isHeld{}; // by the pause
};

[[nodiscard]] auto clockLook(const PlayerId& playerId) -> ClockLook
{
    const auto& control = ctx().timeControl;
    const auto now = ctx().window.GetTime();
    auto look = ClockLook{};
    look.turn = control.turnOf(playerId, now);
    look.bonus = control.bonusOf(playerId, now);
    look.isActing = control.playerId == playerId and not ctx().isGameFreezed and not ctx().isGameOver;
    look.isBonus = look.isActing and look.turn <= 0.0 and look.bonus > 0.0;
    look.hasNoBonus = not look.isBonus and look.bonus < NoBonusSeconds;
    look.isHeld = ctx().gamePause.id != 0;
    // what runs now: the turn, or the bonus once the turn is over
    const auto phaseLeft = look.isBonus ? look.bonus : look.turn;
    const auto isEnding = phaseLeft <= ClockCriticalSeconds;
    if (look.isBonus) {
        look.fraction = control.bonusSeconds > 0.0
            ? static_cast<float>(std::clamp(look.bonus / control.bonusSeconds, 0.0, 1.0))
            : 0.f;
        look.color = isEnding ? redColor() : bonusColor();
    } else {
        look.fraction = control.turnSeconds > 0.0
            ? static_cast<float>(std::clamp(look.turn / control.turnSeconds, 0.0, 1.0))
            : 0.f;
        look.color = isEnding ? redColor() : look.turn <= ClockWarningSeconds ? yellowColor() : greenColor();
    }
    // the last seconds of the turn or of the bonus pulse gently, those of the whole time (nothing is left after them)
    // more
    const auto isCritical = look.turn + look.bonus <= ClockCriticalSeconds;
    if (look.isActing and not look.isHeld and isEnding) {
        const auto wave = 0.5f + 0.5f * std::sin(static_cast<float>(now) * 2.f * std::numbers::pi_v<float> * 1.25f);
        look.pulse = isCritical ? wave : wave * 0.5f;
    }
    if (look.isHeld) { look.color = Fade(look.color, 0.55f); }
    return look;
}

// The ring of the one who acts: what is left of their turn, then of their bonus, from the top, clockwise, over the
// faint whole of it. While the end is near, a glow pulses around it.
auto drawClockRing(const ClockLook& look, const r::Vector2 center, const float radius, const auto& tint) -> void
{
    const auto thick = radius * PlayerRingThickness;
    const auto inner = radius - thick * (1.f - PlayerRingOutside);
    const auto outer = playerRingOuterRadius(radius);
    smooth::ring(center, inner, outer, tint(Fade(look.color, 0.25f)));
    static constexpr auto top = -std::numbers::pi_v<float> * 0.5f;
    if (look.fraction > 0.f) {
        smooth::arc(center, inner, outer, top, top + 2.f * std::numbers::pi_v<float> * look.fraction, tint(look.color));
    }
    if (look.pulse > 0.f) {
        smooth::ring(
            center, outer, playerClockGlowOuterRadius(radius, look.pulse), tint(Fade(look.color, 0.45f * look.pulse)));
    }
}

// The rim of the background around a mark on the circle of a player, which parts it from the circle under it
inline constexpr auto CircleMarkRim = 3.f;

// Where a mark on the circle of a player goes (their time, the pause): above the circle and its ring, off the picture
// and the name beside it, centered over the circle, and on the screen, under the toolbar at the top. It stays off the
// cards, which are under the names.
[[nodiscard]] auto circleMarkBox(const r::Vector2 center, const float radius, const float width, const float height)
    -> r::Rectangle
{
    const auto x = center.x - width * 0.5f;
    const auto margin = BorderMargin * 0.5f;
    // a gap of the rim between the ring and the mark, as between the mark and the toolbar
    const auto above = center.y - playerRingOuterRadius(radius) - CircleMarkRim * 2.f - height;
    const auto toolbarBottom = BorderMargin + ToolbarButtonSize + CircleMarkRim * 2.f;
    const auto y = std::min(std::max(above, toolbarBottom), center.y - radius - height * 0.5f);
    return {std::clamp(x, margin, VirtualW - margin - width), y, width, height};
}

[[nodiscard]] constexpr auto withCircleMarkRim(const r::Rectangle& box) noexcept -> r::Rectangle
{
    return {
        box.x - CircleMarkRim,
        box.y - CircleMarkRim,
        box.width + CircleMarkRim * 2.f,
        box.height + CircleMarkRim * 2.f};
}

// The badge of the time on top of the circle of a player, as the mark of the pause (which takes its place on the
// circle of the one who paused): their bonus time with the hourglass, dim while it isn't used, in the color of the
// bonus while it runs, red once there is none. While they act, the time of their turn before it, in the color of the
// ring. Hovering a part tells what it is. Returns where it is, with its rim.
auto drawTimeBadge(
    const Player& player,
    const r::Vector2 center,
    const float radius,
    const std::optional<r::Rectangle>& trickBounds,
    const bool isAtRight) -> std::optional<r::Rectangle>
{
    const auto& control = ctx().timeControl;
    if (not control.hasState or not ctx().isGameStarted) { return {}; }
    if (const auto& pause = ctx().gamePause; pause.id != 0 and pause.pausedBy == player.id and not ctx().isGameOver) {
        return {};
    }
    const auto look = clockLook(player.id);
    const auto showsTurn = look.isActing and not look.isBonus;
    const auto hasNoBonus = look.hasNoBonus;
    const auto& font = ctx().fontS;
    const auto size = ctx().fontSizeS();
    const auto& icons = ctx().fontTimeIcons;
    const auto iconSize = fontSize(icons);
    const auto icon = hasNoBonus ? HourglassEndIcon : HourglassIcon;
    const auto turnText = clockText(look.turn);
    const auto bonusText = clockText(hasNoBonus ? 0.0 : look.bonus);
    const auto height = size + 6.f;
    const auto padX = height * 0.34f;
    const auto iconGap = height * 0.16f;
    const auto turnTextSize = font.MeasureText(turnText, size, FontSpacing);
    const auto bonusTextSize = font.MeasureText(bonusText, size, FontSpacing);
    const auto iconExtent = icons.MeasureText(icon, iconSize, 0.f);
    const auto turnW = showsTurn ? padX * 2.f + turnTextSize.x : 0.f;
    const auto bonusW = padX * 2.f + iconExtent.x + iconGap + bonusTextSize.x;
    const auto width = turnW + bonusW;
    auto box = circleMarkBox(center, radius, width, height);
    if (trickBounds and CheckCollisionRecs(withCircleMarkRim(box), *trickBounds)) {
        // Stay on the circle's side of the counter, on the same row above the picture.
        const auto gap = CircleMarkRim * 2.f;
        box.x = isAtRight ? trickBounds->x + trickBounds->width + gap : trickBounds->x - width - gap;
    }
    const auto rim = withCircleMarkRim(box);
    smooth::fillRoundedRectangle(rim, 1.f, getGuiColor(BACKGROUND_COLOR));
    const auto neutralFill = getGuiColor(BUTTON, BASE_COLOR_NORMAL);
    const auto neutralText = getGuiColor(BUTTON, TEXT_COLOR_NORMAL);
    const auto bonusFill = look.isBonus ? look.color : neutralFill;
    smooth::fillRoundedRectangle(box, 1.f, bonusFill);
    const auto bonusTextColor = std::invoke([&] -> r::Color {
        if (look.isBonus) { return textColorOn(ColorAlphaBlend(getGuiColor(BACKGROUND_COLOR), bonusFill, WHITE)); }
        if (hasNoBonus) { return contrastingInk(redColor(), bonusFill); }
        const auto dimmed = ColorAlphaBlend(bonusFill, Fade(neutralText, look.isActing ? 0.9f : 0.7f), WHITE);
        return readableTextToward(dimmed, neutralText, luminance(bonusFill));
    });
    const auto midY = box.y + height * 0.5f;
    if (showsTurn) {
        // The ring pulses as time runs out; the pill stays steady so its digits keep the same contrast.
        const auto turnBox = r::Rectangle{box.x, box.y, turnW, height};
        smooth::fillRoundedRectangle(turnBox, 1.f, look.color);
        font.DrawText(
            turnText,
            {turnBox.x + padX, midY - turnTextSize.y * 0.5f},
            size,
            FontSpacing,
            textColorOn(ColorAlphaBlend(bonusFill, look.color, WHITE)));
    }
    const auto bonusX = box.x + turnW + padX;
    icons.DrawText(icon, {bonusX, midY - iconExtent.y * 0.5f}, iconSize, 0.f, bonusTextColor);
    font.DrawText(
        bonusText, {bonusX + iconExtent.x + iconGap, midY - bonusTextSize.y * 0.5f}, size, FontSpacing, bonusTextColor);
    // what the parts are, not the times they show
    if (sceneOwnsMouse()) {
        const auto mouse = r::Mouse::GetPosition();
        if (showsTurn and mouse.CheckCollision(r::Rectangle{box.x, box.y, turnW, height})) {
            ctx().tooltip = ctx().localizeText(GameText::TurnTime);
        } else if (mouse.CheckCollision(r::Rectangle{box.x + turnW, box.y, bonusW, height})) {
            ctx().tooltip = ctx().localizeText(
                hasNoBonus         ? GameText::NoBonusTimeLeft
                    : look.isBonus ? GameText::BonusTimeRunning
                                   : GameText::BonusTime);
        }
    }
    return rim;
}

// What the clock tells the own player in their turn, as it goes: once, that their turn is over and the bonus runs,
// and a tick a second in the last seconds of their whole time
auto updateTimeControl() -> void
{
    auto& control = ctx().timeControl;
    const auto& me = ctx().myPlayerId;
    if (not control.hasState or not control.isRunning or control.playerId != me or ctx().isGameOver) { return; }
    const auto now = ctx().window.GetTime();
    const auto turn = control.turnOf(me, now);
    const auto bonus = control.bonusOf(me, now);
    if (turn <= 0.0 and bonus > 0.0 and not control.hasToldBonus) {
        control.hasToldBonus = true;
        control.tell(GameText::BonusTimeRunning, GameText::None, false, now);
        playSound(ctx().sound.bonusTimeStarted);
    }
    const auto total = turn + bonus;
    if (total <= 0.0 or total > ClockCriticalSeconds) { return; }
    if (const auto second = static_cast<int>(std::ceil(total)); second != control.lastTick) {
        control.lastTick = second;
        playSound(ctx().sound.clockTick);
    }
}

// The colors of a notice over the table: its fill, the border inside its edge (none: the fill), the icon and the title.
// A cooldown fills it with `doneFill` from the left, `done` of its width (0 to 1), as the wait goes.
struct NoticePaint {
    r::Color fill;
    r::Color border;
    r::Color ink;
    float done{};
    r::Color doneFill{};
};

// The colors of the notices of the clock: the ink on `fill`, dark or white
[[nodiscard]] auto noticePaintOn(const r::Color fill) -> NoticePaint
{ return {.fill = fill, .border = fill, .ink = textColorOn(fill)}; }

// The colors of the pause, wherever it is told: those of the buttons of the scheme in `state`
[[nodiscard]] auto pausePaint(const GuiState state = STATE_NORMAL) -> NoticePaint
{
    const auto offset = 3 * static_cast<int>(state);
    return {
        .fill = getGuiColor(BUTTON, BASE_COLOR_NORMAL + offset),
        .border = getGuiColor(BUTTON, BORDER_COLOR_NORMAL + offset),
        .ink = getGuiColor(BUTTON, TEXT_COLOR_NORMAL + offset),
    };
}

// A notice over the table (the clock's, drawTimeNotice, and the pause's, drawGamePause): an icon and a title over an
// optional line, in a pill that comes up a little as it appears, `shownFor` seconds ago. `paintFor` gives its colors
// once it knows where the pill is (where the pause's is pointed at, as a button). Returns where the pill is.
auto drawNoticeBox(
    const char* icon,
    const std::string& title,
    const std::string& text,
    const double shownFor,
    const float alpha,
    std::invocable<const r::Rectangle&> auto paintFor,
    const bool textIsPlayerName = false) -> r::Rectangle
{
    const auto& titleFont = ctx().fontM;
    const auto titleSize = ctx().fontSizeM();
    const auto& textFont = ctx().fontS;
    const auto textSize = ctx().fontSizeS();
    const auto& icons = ctx().fontAwesome;
    const auto iconSize = fontSize(icons);
    const auto iconExtent = icons.MeasureText(icon, iconSize, 0.f);
    const auto titleExtent = titleFont.MeasureText(title, titleSize, FontSpacing);
    const auto padX = titleExtent.y * 0.6f;
    const auto padY = titleExtent.y * 0.3f;
    const auto iconGap = titleExtent.y * 0.35f;
    const auto lineGap = std::empty(text) ? 0.f : titleExtent.y * 0.1f;
    const auto headW = iconExtent.x + iconGap + titleExtent.x;
    const auto nameLines = textIsPlayerName
        ? wrapColoredText(textFont, textSize, {{text, yellowColor()}}, std::max(headW, layout::DialogW - padX * 2.f))
        : std::vector<ColoredLine>{};
    const auto lineH = textFont.MeasureText("Ag", textSize, FontSpacing).y;
    const auto textExtent = std::invoke([&] -> r::Vector2 {
        if (textIsPlayerName) {
            auto width = 0.f;
            for (const auto& line : nameLines) { width = std::max(width, coloredLineWidth(textFont, textSize, line)); }
            return {width, lineH * static_cast<float>(nameLines.size())};
        }
        return text.empty() ? r::Vector2{} : textFont.MeasureText(text, textSize, FontSpacing);
    });
    const auto width = std::max(headW, textExtent.x) + padX * 2.f;
    const auto height = padY * 2.f + titleExtent.y + lineGap + textExtent.y;
    // between YOUR TURN and the own hand, or above the cards in the middle of the table for the offer
    const auto centerY = VirtualH * (ctx().offerButton.isVisible and isOpenNonPassGame() ? 0.27f : 0.71f);
    // it comes up a little as it appears
    const auto rise = (1.f - std::min(1.f, static_cast<float>(shownFor / 0.2))) * titleExtent.y * 0.3f;
    const auto box = r::Rectangle{(VirtualW - width) * 0.5f, centerY - height * 0.5f + rise, width, height};
    const auto roundness = std::min(1.f, titleExtent.y * 0.9f / height);
    const NoticePaint paint = paintFor(box);
    const auto ink = Fade(paint.ink, alpha);
    smooth::fillRoundedRectangle(
        {box.x + 4.f, box.y + 8.f, box.width, box.height}, roundness, Fade(r::Color::Black(), 0.25f * alpha));
    static constexpr auto rim = 3.f;
    smooth::fillRoundedRectangle(
        {box.x - rim, box.y - rim, box.width + rim * 2.f, box.height + rim * 2.f},
        roundness,
        Fade(getGuiColor(BACKGROUND_COLOR), alpha));
    smooth::fillRoundedRectangle(box, roundness, Fade(paint.border, alpha));
    // the border of a button, as wide as theirs (drawRoundedButtonSurface)
    const auto border = std::min(getGuiButtonBorderWidth(), 2.f);
    const auto inner
        = r::Rectangle{box.x + border, box.y + border, box.width - border * 2.f, box.height - border * 2.f};
    const auto innerPoints = smooth::roundedRectanglePoints(inner, smooth::cornerRadius(box, roundness) - border);
    smooth::fillConvexPolygon(innerPoints, Fade(paint.fill, alpha));
    if (paint.done > 0.f) {
        beginClip(inner.x, inner.y, inner.width * std::min(paint.done, 1.f), inner.height);
        smooth::fillConvexPolygon(innerPoints, Fade(paint.doneFill, alpha));
        EndScissorMode();
    }
    const auto headX = box.x + (width - headW) * 0.5f;
    const auto headY = box.y + padY;
    icons.DrawText(icon, {headX, headY + (titleExtent.y - iconExtent.y) * 0.5f}, iconSize, 0.f, ink);
    titleFont.DrawText(title, {headX + iconExtent.x + iconGap, headY}, titleSize, FontSpacing, ink);
    if (textIsPlayerName) {
        drawCenteredLines(textFont, textSize, nameLines, box, headY + titleExtent.y + lineGap, lineH, 0.9f * alpha);
    } else if (not std::empty(text)) {
        textFont.DrawText(
            text,
            {box.x + (width - textExtent.x) * 0.5f, headY + titleExtent.y + lineGap},
            textSize,
            FontSpacing,
            Fade(paint.ink, 0.9f * alpha));
    }
    return box;
}

// The notice of the clock to the own player, over the table for a few seconds: in the color of the bonus when it
// starts, red when there is none left at the start of the turn. Not while the pause is told.
auto drawTimeNotice() -> void
{
    const auto& notice = ctx().timeControl.notice;
    const auto now = ctx().window.GetTime();
    if (notice.title == GameText::None or now >= notice.until or ctx().gamePause.id != 0 or ctx().isGameOver) {
        return;
    }
    const auto alpha
        = static_cast<float>(std::clamp(std::min((now - notice.since) / 0.2, (notice.until - now) / 0.5), 0.0, 1.0));
    const auto paint = noticePaintOn(notice.isWarning ? redColor() : bonusColor());
    drawNoticeBox(
        notice.isWarning ? HourglassEndIcon : HourglassIcon,
        ctx().localizeText(notice.title),
        notice.text == GameText::None ? std::string{} : ctx().localizeText(notice.text),
        now - notice.since,
        alpha,
        [&](const r::Rectangle&) { return paint; });
}

// The mark of the player who paused the game: a pill on the top edge of their circle (where their time is otherwise,
// see `circleMarkBox`) with the pause sign, and the seconds until their opponents may resume while the lockout lasts
// (to everyone, the one who paused too), in the colors of the pause (pausePaint). Hovering it tells who paused. Returns
// where it is, with its rim.
auto drawPauseMark(const Player& player, const r::Vector2 center, const float radius) -> std::optional<r::Rectangle>
{
    const auto& pause = ctx().gamePause;
    if (pause.id == 0 or pause.pausedBy != player.id or ctx().isGameOver) { return {}; }
    const auto isPauser = player.id == ctx().myPlayerId;
    // the same for everyone: the one who paused sees when the others may resume
    const auto seconds = static_cast<int>(std::ceil(std::max(0.0, pause.lockoutEndsAt - ctx().window.GetTime())));
    const auto label = seconds != 0 ? fmt::format("{}", seconds) : std::string{};
    const auto& font = ctx().fontS;
    const auto size = ctx().fontSizeS();
    const auto textW = label.empty() ? 0.f : font.MeasureText(label, size, FontSpacing).x;
    const auto height = size + 6.f;
    const auto barH = height * 0.44f;
    const auto barW = barH * 0.3f;
    const auto barGap = barW * 0.9f;
    const auto signW = barW * 2.f + barGap;
    const auto padX = (height - signW) * 0.5f;
    const auto innerGap = label.empty() ? 0.f : padX * 0.6f;
    const auto width = std::max(height, padX * 2.f + signW + innerGap + textW);
    const auto box = circleMarkBox(center, radius, width, height);
    const auto paint = pausePaint();
    const auto mark = paint.ink;
    // a rim of the background parts the mark from the circle under it, as for the answer to the ready check
    smooth::fillRoundedRectangle(withCircleMarkRim(box), 1.f, getGuiColor(BACKGROUND_COLOR));
    smooth::fillRoundedRectangle(box, 1.f, paint.border);
    // the border of a button, as on the notice of the pause (drawNoticeBox)
    const auto border = std::min(getGuiButtonBorderWidth(), 2.f);
    smooth::fillRoundedRectangle(
        {box.x + border, box.y + border, box.width - border * 2.f, box.height - border * 2.f}, 1.f, paint.fill);
    const auto barY = box.y + (height - barH) * 0.5f;
    const auto signX = box.x + padX;
    r::Rectangle{signX, barY, barW, barH}.Draw(mark);
    r::Rectangle{signX + barW + barGap, barY, barW, barH}.Draw(mark);
    if (not label.empty()) {
        const auto textH = font.MeasureText(label, size, FontSpacing).y;
        font.DrawText(label, {signX + signW + innerGap, box.y + (height - textH) * 0.5f}, size, FontSpacing, mark);
    }
    if (sceneOwnsMouse() and r::Mouse::GetPosition().CheckCollision(box)) {
        ctx().tooltip = isPauser ? std::string{ctx().localizeText(GameText::PausedByYou)}
                                 : fmt::format(fmt::runtime(ctx().localizeText(GameText::PausedBy)), player.name);
    }
    return withCircleMarkRim(box);
}

// The mark of the forehand (the first after the dealer): two fanned cards in a round badge on the lower edge of
// their picture, away from their cards. Hovering it tells what it is. Returns how far it reaches to the side.
auto drawForehandMark(const r::Vector2 center, const float radius, const bool isAtRight, const bool isSideSeat) -> float
{
    const auto markRadius = std::max(radius * 0.40f, 12.f);
    const auto rim = std::max(markRadius * 0.12f, 2.f);
    const auto outer = markRadius + rim;
    const auto diagonal = isSideSeat ? radius * std::numbers::sqrt2_v<float> * 0.5f : 0.f;
    const auto x = center.x + (isAtRight ? diagonal : -diagonal);
    auto down = isSideSeat ? diagonal : radius;
    const auto paintedRadius = outer + smooth::Feather;
    if (isSideSeat) {
        // A short name can leave the mark above the hand, where the frame pulses when we play those cards.
        // Keep clear of the largest pulse, even when the frame is not drawn.
        const auto aura = handTurnAura::maxOutset();
        const auto inwardX = isAtRight ? x : VirtualW - x;
        if (inwardX - paintedRadius < CardBorderMargin + CardWidth + aura) {
            down = std::clamp(ctx().fontSizeM() - aura - paintedRadius, 0.f, diagonal);
        }
    }
    const auto at = r::Vector2{x, center.y + down};
    const auto fill = getGuiColor(BUTTON, BASE_COLOR_NORMAL);
    const auto ink = getGuiColor(BUTTON, TEXT_COLOR_NORMAL);
    // a rim of the background parts the mark from the circle under it, as for the answer to the ready check
    smooth::fillCircle(at, outer, getGuiColor(BACKGROUND_COLOR));
    smooth::fillCircle(at, markRadius, getGuiColor(BUTTON, BORDER_COLOR_NORMAL));
    smooth::fillCircle(at, markRadius - rim * 0.8f, fill);
    // a card turned by `degrees` about the middle of its lower edge, a little under the middle of the mark
    const auto cardH = markRadius * 1.f;
    const auto cardW = cardH * 0.68f;
    const auto pivot = r::Vector2{at.x, at.y + cardH * 0.5f};
    const auto card = [&](const float degrees) {
        const auto angle = degrees * std::numbers::pi_v<float> / 180.f;
        const auto cos = std::cos(angle);
        const auto sin = std::sin(angle);
        auto points
            = smooth::roundedRectanglePoints({pivot.x - cardW * 0.5f, pivot.y - cardH, cardW, cardH}, cardW * 0.18f);
        for (auto& point : points) {
            const auto dx = point.x - pivot.x;
            const auto dy = point.y - pivot.y;
            point = {pivot.x + dx * cos - dy * sin, pivot.y + dx * sin + dy * cos};
        }
        return points;
    };
    const auto back = card(-16.f);
    const auto front = card(14.f);
    smooth::fillConvexPolygon(back, Fade(ink, 0.55f));
    smooth::fillConvexPolygon(front, ink);
    smooth::strokeClosed(front, std::max(rim * 0.6f, 1.5f), fill);
    if (sceneOwnsMouse() and CheckCollisionPointCircle(r::Mouse::GetPosition(), at, outer)) {
        ctx().tooltip = ctx().localizeText(GameText::ForehandMark);
    }
    return diagonal + paintedRadius;
}

struct PlayerCircleMarks {
    std::optional<r::Rectangle> above;
    float forehandOutset{};
};

// The player's picture, or their initial until it comes or when they have no picture.
auto drawPlayerAvatar(const Player& player, const r::Rectangle& dest) -> void
{
    const auto radius = dest.width * 0.5f;
    const auto center = r::Vector2{dest.x + radius, dest.y + radius};
    // Match the faded pictures in the friends list without losing the turn ring.
    const auto tint = [&](const r::Color color) { return player.disconnected ? r::Color{Fade(color, 0.5f)} : color; };
    if (const auto* picture = playerAvatarOf(player)) {
        drawAvatar(*picture, dest, tint(WHITE));
    } else if (player.isBot) {
        drawBotAvatar(center, radius);
    } else {
        smooth::fillCircle(center, radius, tint(getGuiColor(TEXTBOX, BASE_COLOR_NORMAL)));
        smooth::ring(center, radius - 1.f, radius, tint(getGuiColor(TEXTBOX, BORDER_COLOR_NORMAL)));
        const auto name = std::string_view{player.name};
        const auto letter = std::string{name.substr(0, nextCharacter(name, 0))};
        const auto fontSize = std::min(ctx().fontSizeM(), radius * 1.4f);
        const auto letterSize = ctx().fontM.MeasureText(letter, fontSize, FontSpacing);
        ctx().fontM.DrawText(
            letter,
            {center.x - letterSize.x * 0.5f, center.y - letterSize.y * 0.5f},
            fontSize,
            FontSpacing,
            tint(getGuiColor(TEXTBOX, TEXT_COLOR_NORMAL)));
    }
}

// A player of a practice table whose turn it is and who has not acted yet: a bot choosing, or a human deciding. The
// other tables have the time control, whose clock shows the turn.
[[nodiscard]] auto isPlayerThinking(const Player& player) -> bool
{
    if (not isPractice()
        or not ctx().isLivePlayer(player.id)
        or ctx().stage == GameStage::UNKNOWN
        or ctx().turnActionSeen
        or ctx().isRestoringDeal
        or ctx().isGameFreezed
        or ctx().isGameOver
        or gameActionBlocked()
        or isOfferPending()) {
        return false;
    }
    if (ctx().stage != GameStage::PLAYING) { return isPlayerTurn(player.id); }
    // In open play it is the player controlling the hand who decides.
    return isPlayerTurnOnBehalfOfSomeone(player.id)
        or (isPlayerTurn(player.id) and not isSomeonePlayingOnBehalfOf(player.id));
}

// The turn keeps its green name; only the ring and badge change as the time runs down.
[[nodiscard]] auto isPlayerNameTurn(const Player& player) -> bool
{ return player.id == ctx().turnPlayerId and not ctx().isGameFreezed and not ctx().isGameOver; }

[[nodiscard]] auto playerNameColor(const Player& player) -> r::Color
{ return isPlayerNameTurn(player) ? greenColor() : getGuiColor(LABEL, TEXT_COLOR_NORMAL); }

// The moving trail around a thinking player, in the color of their name.
auto drawThinkingRing(const Player& player, const r::Vector2 center, const float radius) -> void
{
    const auto outer = playerRingOuterRadius(radius);
    const auto thick = radius * PlayerRingThickness;
    const auto middle = outer - thick * 0.5f;
    drawBorderTrail(smooth::circlePoints(center, middle), thick, playerNameColor(player), ctx().window.GetTime());
}

// On the player's circle, a green ring while it is their turn and the mark of the forehand when they are the
// forehand. Above the picture, the time of the player or the mark of the pause. Returns the room taken by those marks.
auto drawPlayerCircle(
    const Player& player,
    const r::Rectangle& dest,
    const std::optional<r::Rectangle>& trickBounds,
    const bool isAtRight) -> PlayerCircleMarks
{
    const auto radius = dest.width * 0.5f;
    const auto center = r::Vector2{dest.x + radius, dest.y + radius};
    drawPlayerAvatar(player, dest);
    const auto tint = [&](const r::Color color) { return player.disconnected ? r::Color{Fade(color, 0.5f)} : color; };
    // with the time control, the ring of the one who acts is their clock (in open whist, of the whister who plays the
    // cards of the other)
    const auto clock = ctx().timeControl.hasState ? std::optional{clockLook(player.id)} : std::nullopt;
    const auto color = std::invoke([&] -> std::optional<r::Color> {
        if (clock and clock->isActing) { return std::nullopt; }
        // nobody's turn once the game is over (by a loss on time, say, in the middle of a turn)
        if (ctx().turnPlayerId == player.id and not ctx().isGameFreezed and not ctx().isGameOver) {
            return greenColor();
        }
        return std::nullopt;
    });
    if (isPlayerThinking(player)) {
        drawThinkingRing(player, center, radius);
    } else if (clock and clock->isActing) {
        drawClockRing(*clock, center, radius, tint);
    } else if (color) {
        // over the edge, as the ring of the answer to the ready check
        const auto thick = radius * PlayerRingThickness;
        smooth::ring(center, radius - thick * (1.f - PlayerRingOutside), playerRingOuterRadius(radius), tint(*color));
    }
    const auto forehandOutset = player.id == ctx().forehandId
        ? drawForehandMark(center, radius, isAtRight, player.id != getTableSeats().bottom)
        : 0.f;
    const auto timeBadge = drawTimeBadge(player, center, radius, trickBounds, isAtRight);
    const auto pauseMark = drawPauseMark(player, center, radius);
    return {pauseMark ? pauseMark : timeBadge, forehandOutset};
}

struct PlayerNameLayout {
    r::Vector2 center;
    float pictureInnerEdgeX; // the edge toward the table center, including room for the ring
    r::Vector2 pictureCenter;
    float pictureTopY; // the top of the time or the pause mark above the circle, or of the circle with its ring
};

[[nodiscard]] auto drawPlayerName(const r::Vector2& pos, const Player& player, const Shift shift) -> PlayerNameLayout
{
    const auto trick = animatedTrickCounter(player);
    const auto& name = player.name;
    const auto textSize = measureGuiText(name);
    const auto seats = getTableSeats();
    const auto isBottomSeat = player.id == seats.bottom;
    const auto isAtRight = not isBottomSeat and player.id == seats.left;
    const auto pictureSide = textSize.y * PlayerPictureSide;
    const auto pictureRadius = pictureSide * 0.5f;
    const auto pictureGap = textSize.y * PlayerPictureGap;
    // Keep an opponent's name near the center of their hand, moving it inward if the name needs room at the screen
    // edge or the circle would meet the hand's pulsing border. Move the whole group so the marks stay with it.
    const auto namePos = std::invoke([&] {
        if (isBottomSeat) {
            // drawGameText already leaves half a text height between the name and this point.
            return r::Vector2{pos.x - (myNameGap(textSize) - textSize.y * 0.5f), pos.y};
        }
        const auto halfW = textSize.x * 0.5f;
        auto inwardMin = BorderMargin + halfW;
        const auto aura = handTurnAura::maxOutset();
        const auto aboveAura = std::max(0.f, textSize.y - aura);
        // Fit the ring past the aura's upper inside corner, allowing for both soft edges and a pixel of air.
        const auto ring = playerClockGlowOuterRadius(pictureRadius, 1.f) + smooth::Feather * 2.f;
        if (aboveAura < ring) {
            const auto besideAura = std::sqrt(ring * ring - aboveAura * aboveAura);
            const auto circleMin = CardBorderMargin + CardWidth + aura + besideAura;
            inwardMin = std::max(inwardMin, circleMin - (halfW + pictureGap + pictureRadius));
        }
        return r::Vector2{isAtRight ? std::max(pos.x, inwardMin) : std::min(pos.x, VirtualW - inwardMin), pos.y};
    });
    const auto isTurn = isPlayerNameTurn(player);
    const auto drawName = [&] {
        return withGuiStyle(
            LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER, [&] { return drawGameText(namePos, name, shift).second; });
    };
    const auto anchor
        = isTurn ? withGuiStyle(LABEL, TEXT_COLOR_NORMAL, ColorToInt(playerNameColor(player)), drawName) : drawName();
    const auto trickFontSize = trickCounterFontSize();
    const auto trickY = anchor.y - CardHeight * (isBottomSeat ? 0.15f : 0.6f) + static_cast<float>(trickFontSize);
    const auto trickBounds = std::invoke([&] -> std::optional<r::Rectangle> {
        if (trick.text.empty()) { return {}; }
        const auto size = ctx().fontL.MeasureText(trick.text, static_cast<float>(trickFontSize), FontSpacing);
        // Keep the full label clear even while the number is animated.
        return centeredGuiLabelBounds({anchor.x, trickY}, size);
    });
    // the circle beside the name, on the side of the middle of the table: at the right of the name of the opponent at
    // the left, at the left of the other names (the player's own is at the left of their cards)
    auto pictureCenter = r::Vector2{};
    auto pictureTopY = 0.f;
    const auto pictureInnerEdgeX = std::invoke([&] {
        const auto x = isAtRight ? anchor.x + textSize.x * 0.5f + pictureGap
                                 : anchor.x - textSize.x * 0.5f - pictureGap - pictureSide;
        const auto picture = r::Rectangle{x, anchor.y - pictureRadius, pictureSide, pictureSide};
        const auto ringRadius = playerRingOuterRadius(pictureRadius);
        const auto avatarX = picture.x + pictureRadius;
        const auto [circleMark, forehandOutset] = drawPlayerCircle(player, picture, trickBounds, isAtRight);
        pictureCenter = r::Vector2{avatarX, picture.y + pictureRadius};
        pictureTopY = circleMark ? circleMark->y : pictureCenter.y - ringRadius;
        const auto ringEdgeX = isAtRight ? avatarX + ringRadius : avatarX - ringRadius;
        if (player.isBot) {
            const auto& font = ctx().fontS;
            const auto badge = makeBotSeatBadge(font, ctx().fontSizeS());
            const auto gap = ctx().fontSizeS() * 0.25f;
            const auto outset = std::max(ringRadius + gap, forehandOutset);
            drawBotSeatBadge(font, badge, isAtRight ? avatarX + outset : avatarX - outset - badge.size.x, anchor.y);
        }
        if (not player.disconnected or not hasShift(shift, Shift::Vertical)) { return ringEdgeX; }
        // The badge of an opponent whose connection is gone: on the row of the name, beyond the circle, toward the
        // middle of the table, where nothing else is (the toolbar is above, the trick counter over the cards, the time
        // or the pause on top of the circle, the cards under the name). Past the marks on the circle if they reach
        // into its way.
        static constexpr auto padY = 1.f;
        static constexpr auto badgeGap = 8.f;
        const auto fontSize = ctx().fontSizeS();
        const auto text = connectionBadgeText(player);
        const auto natural = ctx().fontS.MeasureText(text, fontSize, FontSpacing);
        const auto width = natural.x + ConnectionBadgePadX * 2.f;
        const auto height = natural.y + padY * 2.f;
        const auto top = anchor.y - height * 0.5f;
        const auto badgeOutset
            = std::max(ringRadius + badgeGap, forehandOutset + ConnectionBadgeBorder + smooth::Feather);
        const auto isMarkBeside = circleMark and circleMark->y + circleMark->height + badgeGap > top;
        const auto innerX = std::invoke([&] {
            if (isAtRight) {
                const auto x = avatarX + badgeOutset;
                return isMarkBeside ? std::max(x, circleMark->x + circleMark->width + badgeGap) : x;
            }
            const auto x = avatarX - badgeOutset;
            return isMarkBeside ? std::min(x, circleMark->x - badgeGap) : x;
        });
        const auto badgeX = isAtRight ? innerX + width * 0.5f : innerX - width * 0.5f;
        drawConnectionBadge(text, {badgeX, top}, BorderMargin, VirtualW - BorderMargin, padY);
        return isAtRight ? innerX + width + ConnectionBadgeBorder : innerX - width - ConnectionBadgeBorder;
    });
    if (trickBounds) {
        withGuiFont(ctx().fontL, [&] {
            withGuiStyle(DEFAULT, TEXT_SIZE, trickFontSize, [&] {
                withGuiStyle(LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER, [&] {
                    drawGuiLabelAnimatedScale(trick.text, *trickBounds, trick.scaleX, trick.scaleY);
                });
            });
        });
    }
    return {anchor, pictureInnerEdgeX, pictureCenter, pictureTopY};
}

[[nodiscard]] auto isOpenNonPassGame() -> bool
{
    const auto whistsCount = rng::count_if(players(), equalTo(std::string_view{PREF_WHIST}), &Player::whistingChoice);
    return not isAllPassGame()
        and (isMiser() or (isTenGame() and whistsCount == 2) or rng::any_of(players(), equalTo(std::string_view{PREF_OPENLY}), &Player::howToPlayChoice));
}

[[nodiscard]] auto isTwoDefendersOpenMiserOrTen() -> bool
{
    return (isMiser() or isTenGame())
        and rng::count_if(players(), equalTo(std::string_view{PREF_WHIST}), &Player::whistingChoice) == 2;
}

[[nodiscard]] auto declarerId() -> std::optional<PlayerId>
{
    const auto it = rng::find_if(players(), isDeclarer);
    if (it == players().end()) { return std::nullopt; }
    return it->id;
}

[[nodiscard]] auto declaredOfferTotalTricks() -> int
{
    const auto declarer = declarerId();
    if (not declarer.has_value()) { return 0; }
    const auto declarerBid = ctx().player(*declarer).bid;
    if (declarerBid == PREF_MISER) { return 0; }
    if (declarerBid.starts_with(PREF_SIX)) { return 6; }
    if (declarerBid.starts_with(PREF_SEVEN)) { return 7; }
    if (declarerBid.starts_with(PREF_EIGHT)) { return 8; }
    if (declarerBid.starts_with(PREF_NINE)) { return 9; }
    if (declarerBid.starts_with(PREF_TEN)) { return 10; }
    return 0;
}

[[nodiscard]] auto isDeclarer(const Player& player) -> bool
{ return not isDealer(player.id) and not std::empty(player.bid) and player.bid != PREF_PASS; }

[[nodiscard]] auto isActiveWhister(const Player& player) -> bool
{ return player.whistingChoice == PREF_WHIST; }

[[nodiscard]] auto shouldRespondToOffer(const PlayerId& requesterId) -> bool
{
    if (requesterId == ctx().myPlayerId) { return false; }
    if (isDealer(ctx().myPlayerId)) { return false; }
    if (isAllPassGame()) { return false; } // a concession has no answer
    if (isPractice()) {
        const auto& requester = ctx().player(requesterId);
        if (isDeclarer(requester)) { return isActiveWhister(ctx().myPlayer()); }
        if (not isActiveWhister(requester)) { return false; }
        return isDeclarer(ctx().myPlayer()) or isActiveWhister(ctx().myPlayer());
    }
    if (not isOpenNonPassGame()) { return true; }
    const auto& requester = ctx().player(requesterId);
    if (isDeclarer(requester)) { return isActiveWhister(ctx().myPlayer()); }
    if (isTwoDefendersOpenMiserOrTen()) { return true; }
    const auto declarer = declarerId();
    return declarer.has_value() and *declarer == ctx().myPlayerId;
}

[[nodiscard]] auto offerCurrentTricks(const Player& requester) -> int
{
    if (isOpenNonPassGame() and isActiveWhister(requester)) {
        const auto declarer = declarerId();
        assert(declarer.has_value());
        return ctx().player(*declarer).tricksTaken;
    }
    return requester.tricksTaken;
}

[[nodiscard]] auto offerTextKey(const Player& requester) -> GameText
{
    if (isOpenNonPassGame() and isActiveWhister(requester)) { return GameText::GiveMoreTotal; }
    return GameText::TakeMoreTotal;
}

[[nodiscard]] auto offerTricksText(const Player& requester, const int extraTricks) -> std::string
{
    const auto currentTricks = offerCurrentTricks(requester);
    const auto text = ctx().localizeText(offerTextKey(requester));
    return fmt::format(fmt::runtime(text), extraTricks, currentTricks + extraTricks);
}

[[nodiscard]] auto offerGameText(const Player& requester) -> std::string
{
    constexpr auto totalTricksPerDeal = 10;
    const auto remainingTricks = totalTricksPerDeal - sum(players() | rv::transform(&Player::tricksTaken));
    const auto text = ctx().localizeText(GameText::TakeMoreTotal);
    return fmt::format(fmt::runtime(text), remainingTricks, requester.tricksTaken + remainingTricks);
}

[[nodiscard]] auto isOfferPending() -> bool
{ return rng::any_of(players(), equalTo(Offer::OFFER_REQUESTED), &Player::offer); }

// The rules of a new offer, separately from transient blocks such as a pause, which leave an open editor intact.
[[nodiscard]] auto offerRuleRestriction() -> GameText
{
    if (isDealer(ctx().myPlayerId)) { return GameText::YouAreDealer; }
    if (areMyOffersBlocked()) { return GameText::ToolbarOfferBlocked; }
    if (ctx().isDealFinished or ctx().isGameOver) { return GameText::ToolbarOfferDealFinished; }
    if (ctx().stage != GameStage::PLAYING) { return GameText::ToolbarOfferBeforePlay; }
    if (isOfferPending()) { return GameText::ToolbarOfferPending; }
    const auto practice = isPractice();
    if (ctx().isGameFreezed or ctx().isRestoringDeal) { return GameText::ToolbarOfferWait; }

    const auto allPass = isAllPassGame();
    if (not allPass and not isOpenNonPassGame()) { return GameText::ToolbarOfferClosedPlay; }
    const auto& player = ctx().myPlayer();
    const auto declarer = isDeclarer(player);
    const auto whister = isActiveWhister(player);
    if (not allPass and not declarer and not whister) { return GameText::ToolbarOfferNotPlaying; }
    if (practice and not allPass) {
        // the declarer's proposal asks the active defenders; a defender's asks the declarer and the other defender
        const auto botMustAnswer = rng::any_of(players(), [&](const Player& p) {
            return p.isBot and p.id != player.id and (isActiveWhister(p) or (not declarer and isDeclarer(p)));
        });
        // In misère both defending hands may still be closed on the first lead, including after reconnecting.
        if (botMustAnswer and isMiser() and rng::any_of(players(), [](const Player& p) {
                return p.id != ctx().myPlayerId
                    and not isDeclarer(p)
                    and p.hand.empty()
                    and opponentCardCount(p.id) > 0;
            })) {
            return GameText::ToolbarOfferMiserFirstLead;
        }
    }
    const auto playsOwnHand = isMyTurn() and (not practice or not isSomeonePlayingOnMyBehalf());
    if (not playsOwnHand and (allPass or declarer or not isMyTurnOnBehalfOfSomeone())) {
        return GameText::ToolbarOfferNotTurn;
    }
    if (ctx().gameInput.offeredThisTurn) { return GameText::ToolbarOfferNextTurn; }
    if (practice and playsOwnHand and player.hand.empty()) { return GameText::ToolbarOfferWait; }
    return GameText::None;
}

[[nodiscard]] auto isOfferUiVisible() -> bool
{ return ctx().offerPopUp.isVisible or ctx().offerButton.isVisible; }

[[nodiscard]] auto currentOfferText(
    const bool beenClicked, const Player& requester, const std::optional<int> extraTricks = std::nullopt)
{
    const auto offerTarget = extraTricks ? offerTricksText(requester, *extraTricks) : offerGameText(requester);
    if (isAllPassGame()) { return offerTarget; }
    const auto offerOrReveal
        = (isPractice() and not hasOtherHuman()) or beenClicked or (isOpenNonPassGame() and isActiveWhister(requester))
        ? GameText::Offer
        : GameText::RevealCards;
    return fmt::format("{}: {}", ctx().localizeText(offerOrReveal), offerTarget);
}

// Keep a peer's newer offer/decline if it was delivered before the rejection of our own click.
// `marksOfferedThisTurn`: the click that is saved is a proposal, which marks the turn
auto saveOfferUndo(const bool marksOfferedThisTurn = false) -> void
{
    const auto& context = ctx();
    const auto& player = context.myPlayer();
    const auto& requesterId = context.offerPopUp.requesterId;
    const auto requester = context.players.find(requesterId);
    const auto requesterOffer = requester != context.players.end() and requesterId != player.id
        ? std::optional{requester->second.offer}
        : std::nullopt;
    ctx().gameInput.undo.insert_or_assign(
        "MakeOffer",
        [offer = player.offer,
         tricks = player.offerTricks,
         button = context.offerButton,
         popUp = context.offerPopUp,
         marksOfferedThisTurn,
         offeredThisTurn = context.gameInput.offeredThisTurn,
         markRevision = context.gameInput.offeredThisTurnRevision + 1,
         requesterOffer,
         revision = context.gameInput.offerRevision] {
            const auto sameOffer = revision == ctx().gameInput.offerRevision;
            ctx().myPlayer().offer = not sameOffer and offer == Offer::OFFER_REQUESTED ? Offer::NO_OFFER : offer;
            ctx().myPlayer().offerTricks = tricks;
            // The refused request didn't count, whatever happened to the other offers meanwhile. The mark is taken
            // back only if it is still the one it made: a card, or a reconnection, may have changed it since.
            if (marksOfferedThisTurn and ctx().gameInput.offeredThisTurnRevision == markRevision) {
                ctx().gameInput.offeredThisTurn = offeredThisTurn;
                ctx().offerButton.beenClicked = button.beenClicked;
            }
            if (not sameOffer) { return; }
            if (not areMyOffersBlocked()) { ctx().offerButton = button; }
            ctx().offerPopUp = popUp;
            if (requesterOffer and ctx().players.contains(popUp.requesterId)) {
                ctx().player(popUp.requesterId).offer = *requesterOffer;
            }
        });
}

// The top of the offer's buttons (to make one, to accept or decline one), above the hand
inline constexpr auto OfferAnswersY = VirtualH - 364.f - layout::PrimaryH;

auto drawOfferDeclineOption(const float top, bool& checked) -> void
{
    constexpr auto boxSide = 26.f;
    constexpr auto rowH = layout::CompactH;
    constexpr auto pad = layout::PanelPad;
    const auto label = ctx().localizeText(GameText::OfferDeclineForDeal);
    const auto& font = ctx().fontS;
    const auto size = ctx().fontSizeS();
    const auto labelSize = font.MeasureText(label, size, FontSpacing);
    const auto width = pad * 3.f + boxSide + labelSize.x;
    const auto row = r::Rectangle{(VirtualW - width) * 0.5f, top, width, rowH};
    const auto box = r::Rectangle{row.x + pad, row.y + (rowH - boxSide) * 0.5f, boxSide, boxSide};
    const auto state = guiButtonState(row);
    if (roundedWindowUi::withoutGuiPaint([&] { return GuiButton(row, nullptr) != 0; })) { toggleControl(checked); }

    const auto offset = 3 * static_cast<int>(state);
    const auto disabled = state == STATE_DISABLED;
    const auto background = getGuiColor(BACKGROUND_COLOR);
    const auto accent = getGuiColor(BUTTON, BORDER_COLOR_NORMAL + offset);
    const auto fill
        = ColorLerp(background, getGuiColor(BUTTON, BASE_COLOR_NORMAL + offset), state == STATE_NORMAL ? 0.36f : 0.68f);
    roundedWindowUi::surface(row, 12.f, fill, checked ? ColorLerp(fill, accent, 0.42f) : BLANK);
    const auto boxFill = checked ? accent : background;
    const auto boxBorder = disabled ? accent : contrastingInk(accent, fill, 3.f);
    roundedWindowUi::surface(box, 5.f, boxFill, boxBorder, 2.f);
    const auto textColor = getGuiColor(LABEL, disabled ? TEXT_COLOR_DISABLED : TEXT_COLOR_NORMAL);
    if (checked) {
        const auto mark = disabled ? background : contrastingInk(background, boxFill);
        const auto corner = r::Vector2{box.x + 11.f, box.y + 18.f};
        smooth::line({box.x + 6.f, box.y + 13.f}, corner, 2.5f, mark);
        smooth::line(corner, {box.x + 20.f, box.y + 8.f}, 2.5f, mark);
        smooth::fillCircle(corner, 1.25f, mark);
    }
    font.DrawText(
        label,
        {box.x + boxSide + pad, row.y + (rowH - labelSize.y) * 0.5f},
        size,
        FontSpacing,
        disabled ? textColor : contrastingInk(textColor, fill));
}

auto drawOfferButton() -> void
{
    if (not isOfferUiVisible() or isDealer(ctx().myPlayerId)) { return; }
    const auto& requester = ctx().myPlayer();
    if (requester.whistingChoice == PREF_PASS and requester.bid == PREF_PASS and not isAllPassGame()) { return; }

    const auto actionsBlocked = gameActionReleaseBlocked() or (isPractice() and ctx().gameInput.cardPlay.has_value());
    static constexpr auto buttonH = layout::PrimaryH;
    static constexpr auto pad = layout::Pad;
    static constexpr auto gap = layout::Gap;
    static constexpr auto buttonY = OfferAnswersY;
    const auto textAccept = upperText(ctx().localizeText(GameText::ACCEPT));
    const auto textDecline = upperText(ctx().localizeText(GameText::DECLINE));
    const auto acceptDeclineW = std::max(
        layout::ButtonW,
        (pad * 2.f)
            + std::max(
                ctx().fontM.MeasureText(textAccept, ctx().fontSizeM(), FontSpacing).x,
                ctx().fontM.MeasureText(textDecline, ctx().fontSizeM(), FontSpacing).x));
    const auto totalW = acceptDeclineW * 2.f + gap;
    if (ctx().offerPopUp.isVisible) {
        assert(not ctx().offerButton.isPossible);
        const auto acceptX = (VirtualW * 0.5f) - (totalW * 0.5f);
        auto& popUp = ctx().offerPopUp;
        const auto& offerSender = ctx().player(popUp.requesterId);
        const auto canDeclineDeclarer = not ctx().declarerOffersBlocked
            and requester.bid == PREF_PASS
            and isActiveWhister(requester)
            and isDeclarer(offerSender);
        const auto canDeclineDefender
            = not ctx().defenderOffersBlocked and isDeclarer(requester) and isActiveWhister(offerSender);
        const auto canDeclineForDeal = canDeclineDeclarer or canDeclineDefender;
        // Leave room for the option without moving the offer caption or overlapping the cards.
        const auto answerH = canDeclineForDeal ? 84.f : buttonH;
        if (canDeclineForDeal) {
            withGuiState(STATE_DISABLED, actionsBlocked, [&] {
                drawOfferDeclineOption(buttonY + answerH + layout::LineGap, popUp.declineForDeal);
            });
        }
        const auto handleOffer = [&](Offer offer) {
            playOfferSound(offer);
            const auto declineForDeal = offer == Offer::OFFER_DECLINED and canDeclineForDeal and popUp.declineForDeal;
            if (not sendMakeOffer(offer, 0, declineForDeal)) { return; }
            if (offer == Offer::OFFER_ACCEPTED) { ctx().offerStatusMessage.clear(); }
            if (isPractice() or declineForDeal) { return; }
            saveOfferUndo();
            ctx().offerPopUp.isVisible = false;
            ctx().myPlayer().offer = offer;
            whenOfferDeclined(ctx().myPlayerId);
        };
        const auto answer = [&](const float x, const std::string& text, const bool disabled = false) {
            return withGuiState(STATE_DISABLED, actionsBlocked or disabled, [&] {
                return drawRoundedButtonInput({x, buttonY, acceptDeclineW, answerH}, text.c_str());
            });
        };
        if (answer(acceptX, textAccept, canDeclineForDeal and popUp.declineForDeal)) {
            handleOffer(Offer::OFFER_ACCEPTED);
        } else if (answer(acceptX + gap + acceptDeclineW, textDecline)) {
            handleOffer(Offer::OFFER_DECLINED);
        }
        return;
    }
    if (ctx().offerButton.isVisible and not areMyOffersBlocked()) {
        assert(ctx().offerButton.isPossible);
        assert(not ctx().offerPopUp.isVisible);
        const auto useToggleGroup = isOpenNonPassGame();
        const auto maxTricks = isPractice() and useToggleGroup
            ? 10 - sum(players() | rv::transform(&Player::tricksTaken))
            : static_cast<int>(std::ssize(ctx().myPlayer().hand));
        const auto currentTricks = offerCurrentTricks(requester);
        if (useToggleGroup
            and (ctx().offerButton.selectedTricks < 0 or ctx().offerButton.selectedTricks > maxTricks
                 or ctx().offerButton.currentTricks != currentTricks)) {
            const auto defaultExtraTricks = declaredOfferTotalTricks() - currentTricks;
            ctx().offerButton.selectedTricks = std::clamp(defaultExtraTricks, 0, maxTricks);
            ctx().offerButton.currentTricks = currentTricks;
        }
        const auto extraTricks = useToggleGroup ? ctx().offerButton.selectedTricks : 0;
        const auto offerText = upperText(currentOfferText(
            ctx().offerButton.beenClicked, requester, useToggleGroup ? std::optional{extraTricks} : std::nullopt));
        const auto maxOfferText = upperText(currentOfferText(
            ctx().offerButton.beenClicked, requester, useToggleGroup ? std::optional{maxTricks} : std::nullopt));
        if (isSceneKeyPressed(KEY_ESCAPE)) {
            playSound(UiSound::Close);
            ctx().offerButton.isVisible = false;
            return;
        }
        const auto offerW = std::max(
            layout::ButtonW,
            (pad * 2.0f) + ctx().fontM.MeasureText(maxOfferText.c_str(), ctx().fontSizeM(), FontSpacing).x);
        const auto buttonX = (VirtualW * 0.5f) - (offerW * 0.5f);
        if (useToggleGroup) {
            auto toggleIndex = extraTricks;
            const auto toggleItemW = (pad * 1.2f)
                + ctx().fontM.MeasureText(std::to_string(maxTricks).c_str(), ctx().fontSizeM(), FontSpacing).x;
            const auto togglePad = static_cast<float>(GuiGetStyle(TOGGLE, GROUP_PADDING));
            const auto toggleGroupW
                = (toggleItemW * static_cast<float>(maxTricks + 1)) + (togglePad * static_cast<float>(maxTricks));
            const auto toggleX = (VirtualW * 0.5f) - (toggleGroupW * 0.5f);
            auto cell = r::Rectangle{toggleX, buttonY - gap - layout::ControlH, toggleItemW, layout::ControlH};
            // This single-row group keeps GuiToggle's input and cannot deselect its current choice.
            for (auto i = 0; i <= maxTricks; ++i) {
                const auto selected = i == toggleIndex;
                auto toggled = selected;
                withGuiState(STATE_DISABLED, isPractice() and actionsBlocked, [&] {
                    drawRoundedToggle(cell, std::to_string(i).c_str(), toggled);
                });
                if (not selected and toggled) {
                    playSound(UiSound::Select);
                    toggleIndex = i;
                }
                cell.x += cell.width + togglePad;
            }
            ctx().offerButton.selectedTricks = std::clamp(toggleIndex, 0, maxTricks);
        }
        const auto sent = withGuiState(STATE_DISABLED, actionsBlocked, [&] {
            return drawRoundedButton({buttonX, buttonY, offerW, buttonH}, offerText.c_str(), UiSound::Send);
        });
        if (sent) {
            const auto tricks = useToggleGroup ? ctx().offerButton.selectedTricks : 0;
            if (not sendMakeOffer(Offer::OFFER_REQUESTED, tricks) or isPractice()) { return; }
            saveOfferUndo(not isAllPassGame());
            ctx().myPlayer().offerTricks = tricks;
            ctx().myPlayer().offer = Offer::OFFER_REQUESTED;
            if (not isAllPassGame()) { setOfferedThisTurn(true); }
            ctx().offerPopUp.requesterId = ctx().myPlayerId;
            ctx().offerButton.beenClicked = true;
            ctx().offerButton.isPossible = false;
            ctx().offerButton.isVisible = false;
            return;
        }
    }
}

// Centered on the screen, as the cards in the middle of the table, wherever the own hand begins (myHandLayout).
[[nodiscard]] auto drawYourTurn(const float handTop, const float gap, const PlayerId& playerId, const bool hasOffer)
    -> std::optional<float>
{
    if (isOfferPending() or isOfferUiVisible() or isInitialDealAnimating()) { return std::nullopt; }
    const auto isPlayerTurnOnBehalfOfSomeone = pref::isPlayerTurnOnBehalfOfSomeone(playerId);
    if (ctx().isGameFreezed
        or gameActionBlocked()
        or ((not isPlayerTurn(playerId) or isSomeonePlayingOnBehalfOf(playerId))
            and not isPlayerTurnOnBehalfOfSomeone)) {
        return std::nullopt;
    }
    const auto text = std::invoke([&] {
        if (isPlayerTurnOnBehalfOfSomeone) {
            const auto& playerName = ctx().player(ctx().player(playerId).playsOnBehalfOf).name;
            return fmt::format("{} {}", ctx().localizeText(GameText::YourTurnFor), playerName);
        }
        return ctx().localizeText(GameText::YourTurn);
    });
    const auto textSize = measureGuiText(text);
    const auto textX = (VirtualW - textSize.x) * 0.5f;
    const auto textY = (handTop + BidOriginY + BidMenuH - textSize.y) * 0.5f;
    static constexpr auto shift = 110.f;
    auto rect = r::Rectangle{textX + gap * 0.5f, textY - gap * 0.5f - shift, textSize.x + gap, textSize.y + gap};
    if (ctx().stage == GameStage::PLAYING) {
        if (isPlayerTurnOnBehalfOfSomeone) {
            // The own card can already be in the bottom slot. Reserve that space even before it arrives.
            if (hasOffer) { return std::nullopt; } // keep the active offer caption in its usual row
            rect.y = std::max(rect.y, playSlots().bottom.y + CardHeight + CardHeight / 10.f);
        } else if (ctx().cardsOnTable.contains(playerId)) {
            return std::nullopt; // the played card has arrived, but the next turn has not
        }
    }
    const auto arrowStyle = ctx().settingsMenu.loadedColorScheme == "dracula" ? BASE_COLOR_NORMAL : TEXT_COLOR_NORMAL;
    if (isPlayerTurnOnBehalfOfSomeone) {
        static const auto arrowSize = ctx().fontSizeXL();
        const auto isLeft = getOpponentIds().first == ctx().player(playerId).playsOnBehalfOf;
        const auto arrowY = rect.y + rect.height - arrowSize;
        const auto arrow = isLeft ? r::Vector2{rect.x - arrowSize, arrowY} //
                                  : r::Vector2{rect.x + rect.width, arrowY};
        ctx().fontAwesomeXL.DrawText(
            isLeft ? LeftArrowIcon : RightArrowIcon, arrow, arrowSize, getGuiColor(arrowStyle));
    } else if (ctx().stage == GameStage::PLAYING) {
        static const auto arrowSize = ctx().fontSizeXL();
        const auto arrow = r::Vector2{rect.x + rect.width, rect.y};
        ctx().fontAwesomeXL.DrawText(DownArrowIcon, arrow, arrowSize * .9f, getGuiColor(arrowStyle));
    }
    GuiLabel(rect, text.c_str());
    return rect.y + rect.height;
}

[[nodiscard]] auto whistText(const std::string_view choice) -> std::string
{
    if (choice.empty()) { return {}; }
    if (isMiser() or isTenGame()) {
        if (choice == PREF_PASS) { return ctx().localizeText(whistingChoiceToGameText(PREF_TRUST)); }
        if (choice == PREF_WHIST) {
            return ctx().localizeText(whistingChoiceToGameText(isMiser() ? PREF_CATCH : PREF_CHECK));
        }
    }
    return ctx().localizeText(whistingChoiceToGameText(choice));
}

[[nodiscard]] auto cardCount(const std::list<const Card*>& hand, const DrawPosition drawPosition) -> int
{
    return not std::empty(hand) ? std::ssize(hand)
                                : (isRight(drawPosition) ? ctx().rightCardCount : ctx().leftCardCount);
}

[[nodiscard]] auto sideHandGapY(const int cardCount, const int tricksTaken) -> float
{
    const auto defaultGapY = handCardGapY(static_cast<std::size_t>(cardCount));
    if (cardCount > 10) { return defaultGapY * 0.8f; }
    if (cardCount < 10 or tricksTaken == 0) { return defaultGapY; }
    return defaultGapY * 0.9f;
}

[[nodiscard]] auto shouldHideBid(const Player& player) -> bool
{ return player.bid == PREF_PASS and ctx().stage != GameStage::BIDDING and ctx().bidding.rank != AllRanks; }

[[nodiscard]] auto activeSeatDecision(Player& player) -> const SeatDecision*
{
    const auto now = ctx().window.GetTime();
    auto& decisions = player.seatDecisions;
    while (not decisions.empty() and now >= decisions.front().startedAt + SeatDecision::duration) {
        decisions.pop_front();
    }
    return not decisions.empty() and now >= decisions.front().startedAt ? &decisions.front() : nullptr;
}

[[nodiscard]] auto seatDecisionEmphasis(const SeatDecision* const decision) -> float
{
    if (not decision) { return 0.f; }
    const auto now = ctx().window.GetTime();
    const auto t
        = static_cast<float>(std::clamp((decision->startedAt + SeatDecision::duration - now) / 0.45, 0.0, 1.0));
    return t * t * (3.f - 2.f * t);
}

struct DecisionHighlight {
    r::Color textColor;
    r::Color redSuitColor;
};

[[nodiscard]] auto drawDecisionHighlight(const r::Rectangle& textBounds, const float emphasis) -> DecisionHighlight
{
    const auto normalText = getGuiColor(TEXT_COLOR_NORMAL);
    const auto normalRed = redColor();
    if (emphasis <= 0.f) { return {normalText, normalRed}; }
    const auto fill = bonusColor();
    const auto pillInk = textColorOn(fill);
    const auto pillRed = contrastingInk(normalRed, fill, 3.f);
    const auto padX = textBounds.height * 0.35f;
    const auto padY = textBounds.height * 0.18f;
    const auto box = r::Rectangle{
        textBounds.x - padX, textBounds.y - padY, textBounds.width + padX * 2.f, textBounds.height + padY * 2.f};
    const auto roundness = std::min(1.f, textBounds.height * 0.75f / box.height);
    smooth::fillRoundedRectangle(
        {box.x + 3.f, box.y + 6.f, box.width, box.height}, roundness, Fade(r::Color::Black(), 0.25f * emphasis));
    smooth::fillRoundedRectangle(box, roundness, Fade(fill, emphasis));
    return {ColorLerp(normalText, pillInk, emphasis), ColorLerp(normalRed, pillRed, emphasis)};
}

auto drawSeatDecisionText(const r::Vector2 pos, const std::string& text, const Shift shift, const float emphasis = 0.f)
    -> void
{
    if (text.empty()) { return; }
    const auto size = measureGuiText(text);
    const auto anchor = gameTextAnchor(pos, size, shift);
    const auto textBounds = r::Rectangle{anchor.x - size.x * 0.5f, anchor.y - size.y * 0.5f, size.x, size.y};
    const auto highlight = drawDecisionHighlight(textBounds, emphasis);
    if (isRedSuit(text)) {
        drawRankAndSuitText(
            text, ctx().fontL, ctx().fontSizeM(), anchor - size * 0.5f, highlight.textColor, highlight.redSuitColor);
    } else {
        withGuiStyle(
            LABEL, TEXT_COLOR_NORMAL, ColorToInt(highlight.textColor), [&] { drawGuiLabelCentered(text, anchor); });
    }
}

auto drawSeatDecision(const r::Vector2 pos, Player& player, const Shift shift) -> void
{
    const auto* decision = activeSeatDecision(player);
    const auto emphasis = seatDecisionEmphasis(decision);
    if (not decision or decision->kind == SeatDecision::Kind::Whist) {
        const auto text = whistText(decision ? decision->choice : player.whistingChoice);
        if (not text.empty()) {
            drawSeatDecisionText(pos, text, shift, emphasis);
            return;
        }
    }
    const auto isBidDecision = decision and decision->kind == SeatDecision::Kind::Bid;
    if (isBidDecision or not shouldHideBid(player)) {
        const auto& choice = isBidDecision ? decision->choice : player.bid;
        withGuiFont(ctx().fontL, [&] {
            withGuiStyle(DEFAULT, TEXT_SIZE, static_cast<int>(ctx().fontSizeM()), [&] {
                drawSeatDecisionText(
                    pos, std::string{ctx().localizeBid(choice)}, shift, isBidDecision ? emphasis : 0.f);
            });
        });
    }
}

// The lines of the files of a set of phrases, by language: line N is the same phrase in each.
using PhraseSet = std::array<std::vector<std::string>, std::to_underlying(GameLang::Count)>;

[[nodiscard]] auto isPhraseLine(const std::string_view line) noexcept -> bool
{ return not std::empty(line) and not line.starts_with('#'); }

[[nodiscard]] auto phraseSets() -> const std::array<PhraseSet, 2>&
{
    static const auto sets = std::invoke([] {
        const auto lines = [](const std::string_view text) {
            return text | rv::split('\n') | rv::transform([](auto&& rng) { return rng | ToString; }) | rng::to_vector;
        };
        auto result = std::array<PhraseSet, 2>{};
        for (auto i = 0uz; i < std::to_underlying(GameLang::Count); ++i) {
            result[0][i] = lines(pref::phrases(static_cast<GameLang>(i)));
            result[1][i] = lines(pref::defaultPhrases(static_cast<GameLang>(i)));
        }
        return result;
    });
    return sets;
}

// The phrases of the menu in a language: subscribers get the private set (`phrases*.txt`), everyone else the default
// one. The subscription is known only after the login and may differ from one login to the next.
[[nodiscard]] auto menuPhrases(const GameLang lang, const bool hasSubscription) -> const std::vector<std::string>&
{
    using PhrasesByLang = std::array<std::vector<std::string>, std::to_underlying(GameLang::Count)>;
    static const auto phrasesBySet = std::invoke([] {
        auto result = std::array<PhrasesByLang, 2>{};
        for (auto set = 0uz; set < std::size(result); ++set) {
            for (auto i = 0uz; i < std::size(result[set]); ++i) {
                result[set][i] = phraseSets()[set][i] | rv::filter(isPhraseLine) | rng::to_vector;
            }
        }
        return result;
    });
    return phrasesBySet[hasSubscription ? 0 : 1][std::to_underlying(lang)];
}

// A phrase, sent in any language, in the language of this player; any other text as it is.
[[nodiscard]] auto localizePhrase(const std::string& text) -> const std::string&
{
    if (not isPhraseLine(text)) { return text; }
    for (const auto& set : phraseSets()) {
        for (const auto& lines : set) {
            const auto it = rng::find(lines, text);
            if (it == std::end(lines)) { continue; }
            const auto& mine = set[std::to_underlying(ctx().lang)];
            const auto index = static_cast<std::size_t>(it - std::begin(lines));
            return index < std::size(mine) and isPhraseLine(mine[index]) ? mine[index] : text;
        }
    }
    return text;
}

auto drawSpeechBubble(
    const r::Vector2& tip,
    const PlayerId& playerId,
    const BubbleTail tail,
    const float bottomY = std::numeric_limits<float>::max()) -> void
{
    if (not ctx().phrasesMenu.text.contains(playerId) or std::empty(ctx().phrasesMenu.text[playerId])) { return; }
    drawSpeechBubbleText(tip, localizePhrase(ctx().phrasesMenu.text[playerId]), tail, bottomY);
    waitFor(
        5s,
        [](void* ud) {
            auto id = static_cast<PlayerId*>(ud);
            auto _ = gsl::finally([&] { delete id; });
            ctx().phrasesMenu.text.erase(*id);
        },
        new PlayerId{playerId});
}

auto drawMyHand() -> void
{
    using enum Shift;
    using enum DrawPosition;
    const auto seats = getTableSeats();
    auto& player = ctx().player(seats.bottom);
    const auto isOwn = seats.bottom == ctx().myPlayerId;
    const auto baseCardCount = not std::empty(player.hand) ? std::ssize(player.hand) : ctx().bottomCardCount;
    const auto layout = isOwn ? currentMyHandLayoutMetrics()
                              : currentSideHandLayoutMetrics(seats.bottom, static_cast<int>(baseCardCount));
    const auto cardFirstLeftTopPos = layout.firstLeftTopPos;
    const auto totalWidth = layout.totalSpan;
    const auto cardCenterY = cardFirstLeftTopPos.y + CardHeight * 0.5f;
    const auto cardFirstLeftCenterPos = r::Vector2{cardFirstLeftTopPos.x, cardCenterY};
    const auto cardLastRightCenterPos = r::Vector2{cardFirstLeftTopPos.x + totalWidth, cardCenterY};
    static constexpr auto gap = CardHeight / 27.f;
    const auto hasOffer = not std::empty(ctx().offerPopUp.requesterId) and not(isPractice() and isAllPassGame());
    const auto turnBottom = isOwn ? drawYourTurn(cardFirstLeftTopPos.y, gap, player.id, hasOffer) : std::nullopt;
    if (isOwn) {
        if (!ctx().initialDealAnimations.contains(player.id)) {
            if (const auto progress = myHandDiscardProgress(); progress.has_value()) {
                drawAnimatedMyDiscardHand(player, *progress);
            } else if (const auto reflowProgress = myHandReflowProgress(); reflowProgress.has_value()) {
                drawAnimatedMyHandCards(player, *reflowProgress);
            } else {
                drawCards(cardFirstLeftTopPos, player, Negative | Horizont, myHandLayout(std::size(player.hand)).gapX);
            }
        }
    } else {
        const auto cardCount = std::empty(player.hand)
            ? hiddenHandVisualCardCount(seats.bottom, static_cast<int>(baseCardCount))
            : visibleHandVisualCardCount(seats.bottom, static_cast<int>(baseCardCount));
        const auto gapX = myHandLayout(static_cast<std::size_t>(std::max(cardCount, 1))).gapX;
        drawCards(cardFirstLeftTopPos, player, Negative | Horizont, cardCount, gapX);
    }
    auto& offerStatus = ctx().offerStatusMessage;
    if (offerStatus.text != GameText::None and ctx().window.GetTime() >= offerStatus.visibleUntil) {
        offerStatus.clear();
    }
    const auto showOfferStatus = offerStatus.text != GameText::None
        and not ctx().offerPopUp.isVisible
        and (not hasOffer or offerStatus.text == GameText::OfferAccepted);
    const auto playerName = drawPlayerName(cardFirstLeftCenterPos, player, Negative | Horizont);
    if (isOwn and isDecisionOddsActive()) {
        const auto turnPlayer = ctx().players.find(ctx().turnPlayerId);
        if (canShowTalonDiscardOdds()) {
            if (const auto* odds = activeDecisionOdds()) {
                drawTalonOddsSummary(*odds);
            } else {
                drawDecisionOddsStatusAboveCards();
            }
        } else if (
            turnPlayer != ctx().players.end()
            and canShowPlayDecisionOdds(turnPlayer->second)
            and not activeDecisionOdds()) {
            drawDecisionOddsStatusAboveCards();
        }
    }
    drawSeatDecision(cardLastRightCenterPos, player, Positive | Horizont);
    auto phraseTipY = playerName.pictureTopY - gap;
    // From the dealer's seat, the bottom hand belongs to another player. Keep their status above the circle's
    // other marks, between the last trick and the hand, and leave the room above it to their phrases and messages.
    if (not isOwn and player.disconnected) {
        const auto left = lastTrickRightX() + gap;
        const auto right = cardFirstLeftTopPos.x - handTurnAura::maxOutset() - gap;
        if (right - left > ConnectionBadgePadX * 2.f) {
            static constexpr auto padY = 1.f;
            const auto text = connectionBadgeText(player);
            const auto size = ctx().fontS.MeasureText(text, ctx().fontSizeS(), FontSpacing);
            const auto top = phraseTipY - size.y - padY * 2.f;
            drawConnectionBadge(text, {playerName.pictureCenter.x, top}, left, right, padY);
            phraseTipY = top - gap;
        }
    }
    // Above the circle and its marks, and above cards raised by a tenth of a card (drawCards).
    drawSpeechBubble(
        {playerName.pictureCenter.x, phraseTipY},
        seats.bottom,
        BubbleTail::Down,
        cardFirstLeftTopPos.y - CardHeight / 10.f - gap);
    if (hasOffer or showOfferStatus) {
        const auto& font = ctx().fontM;
        const auto offerTextSize = getGuiTextSize();
        const auto box = r::Rectangle{BorderMargin, 0.f, VirtualW - 2.f * BorderMargin, 0.f};
        const auto wrap = [&](const PlayerNameView name, const std::string& text) {
            const auto color = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
            return wrapColoredText(
                font, offerTextSize, {{std::string{name}, yellowColor()}, {": " + text, color}}, box.width);
        };
        const auto offerLines = [&] {
            if (showOfferStatus) {
                const auto statusText = offerStatus.tricks ? fmt::format(
                                                                 fmt::runtime(ctx().localizeText(offerStatus.text)),
                                                                 offerStatus.tricks->first,
                                                                 offerStatus.tricks->second)
                                                           : ctx().localizeText(offerStatus.text);
                return wrap(offerStatus.name, statusText);
            }
            const auto& requester = ctx().player(ctx().offerPopUp.requesterId);
            return wrap(
                requester.name,
                isOpenNonPassGame() ? offerTricksText(requester, requester.offerTricks) : offerGameText(requester));
        }();
        const auto lineH = font.MeasureText("Ag", offerTextSize, FontSpacing).y;
        const auto linesH = lineH * static_cast<float>(offerLines.size());
        // Keep offer captions centered between the own card on the table and the answers (drawOfferButton).
        // When an offer reply shares the center with "Your turn", place it below "Your turn".
        const auto cardBottom = playSlots().bottom.y + CardHeight;
        const auto usualTop = (cardBottom + OfferAnswersY - linesH) * 0.5f;
        const auto top = showOfferStatus and turnBottom ? std::max(usualTop, *turnBottom + gap) : usualTop;
        drawCenteredLines(font, offerTextSize, offerLines, box, top, lineH);
    }
    // drawDebugHorzLine(cardCenterY, "cardCenterY");
    // drawDebugDot(cardFirstLeftCenterPos, "cardFirstLeftCenterPos");
    // drawDebugDot(cardLastRightCenterPos, "cardLastRightCenterPos");
    // drawDebugVertLine(playerNameCenter.x, "playerNameCenterX");
    // drawDebugVertLine(VirtualW * 0.5f, "screenCenter");
    // drawDebugHorzLine(VirtualH * 0.5f, "screnCenter");
}

auto drawOpponentHand(const DrawPosition drawPosition) -> void
{
    using enum Shift;
    const auto isRightSeat = isRight(drawPosition);
    const auto playerId = std::invoke([&] {
        const auto [leftId, rightId] = getOpponentIds();
        return isRightSeat ? rightId : leftId;
    });
    auto& player = ctx().player(playerId);
    const auto baseCardCount = pref::cardCount(player.hand, drawPosition);
    const auto layout = currentSideHandLayoutMetrics(playerId, baseCardCount);
    const auto cardCount = std::empty(player.hand) ? hiddenHandVisualCardCount(playerId, baseCardCount)
                                                   : visibleHandVisualCardCount(playerId, baseCardCount);
    const auto cardGapY = sideHandGapY(std::max(cardCount, 1), player.tricksTaken);
    const auto totalHeight = layout.totalSpan;
    const auto cardFirstLeftTopPos = layout.firstLeftTopPos;
    const auto cardCenterX = cardFirstLeftTopPos.x + CardWidth * 0.5f;
    const auto cardFirstCenterTopPos = r::Vector2{cardCenterX, cardFirstLeftTopPos.y};
    const auto cardLastCenterBottomPos = r::Vector2{cardCenterX, cardFirstLeftTopPos.y + totalHeight};
    drawCards(cardFirstLeftTopPos, player, (isRightSeat ? Negative : Positive) | Vertical, cardCount, cardGapY);
    const auto playerName = drawPlayerName(cardFirstCenterTopPos, player, Negative | Vertical);
    drawSeatDecision(cardLastCenterBottomPos, player, Positive | Vertical);
    const auto phraseGap = ctx().fontSizeM() * 0.25f;
    const auto phraseX = playerName.pictureInnerEdgeX + (isRightSeat ? -phraseGap : phraseGap);
    drawSpeechBubble(
        {phraseX, cardFirstLeftTopPos.y - VirtualH / 25.f},
        playerId,
        isRightSeat ? BubbleTail::Right : BubbleTail::Left);
    // drawDebugVertLine(cardCenterX, "cardCenterX");
    // drawDebugDot(cardFirstCenterTopPos, "cardFirstCenterTopPos");
    // drawDebugDot(cardLastCenterBottomPos, "cardLastCenterBottomPos");
    // drawDebugVertLine(playerName.center.x, "playerNameCenterX");
}

auto drawRightHand() -> void
{ drawOpponentHand(DrawPosition::Right); }

auto drawLeftHand() -> void
{ drawOpponentHand(DrawPosition::Left); }

auto drawPlayedCards() -> void
{
    const auto& slots = playSlots();
    const auto seats = getTableSeats();
    drawPassGameTalon();
    drawMovingCards();
    if (std::empty(ctx().cardsOnTable)) { return; }
    if (ctx().cardsOnTable.contains(seats.left) and not isCardMoving(seats.left)) {
        drawFace(ctx().cardsOnTable.at(seats.left)->faceTexture(), slots.left);
    }
    if (ctx().cardsOnTable.contains(seats.right) and not isCardMoving(seats.right)) {
        drawFace(ctx().cardsOnTable.at(seats.right)->faceTexture(), slots.right);
    }
    if (ctx().cardsOnTable.contains(seats.bottom) and not isCardMoving(seats.bottom)) {
        drawFace(ctx().cardsOnTable.at(seats.bottom)->faceTexture(), slots.bottom);
    }
}

auto drawPendingTalonReveal() -> void
{
    if (std::empty(ctx().pendingTalonReveal)) { return; }
    const auto positions = pendingTalonRevealPositions();
    static constexpr auto gap = CardWidth / 5.f;
    const auto count = static_cast<float>(std::size(ctx().pendingTalonReveal));
    const auto totalWidth = CardWidth * count + gap * std::max(0.f, count - 1.f);
    const auto startX = (VirtualW - totalWidth) * 0.5f;
    const auto startY = -CardHeight * 1.3f;
    auto fromPositions = std::vector<r::Vector2>{};
    fromPositions.reserve(std::size(ctx().pendingTalonReveal));
    for (const auto [i, _] : ctx().pendingTalonReveal | rv::enumerate) {
        fromPositions.push_back({startX + static_cast<float>(i) * (CardWidth + gap), startY});
    }
    const auto appearDuration = groupedCardMotionDurationMs(fromPositions, positions) / 1000.0;
    const auto revealProgress = std::clamp(
        static_cast<float>((ctx().window.GetTime() - ctx().pendingTalonRevealStartedAt) / appearDuration), 0.0f, 1.0f);
    const auto easedProgress = easeOutCubic(revealProgress);
    const auto showCenterShine = revealProgress >= 1.0f && ctx().window.GetTime() < ctx().pendingTalonRevealUntil;
    const auto shineStartTime = ctx().pendingTalonRevealStartedAt + appearDuration;
    static constexpr auto talonCenterShineSpeed = 1.7f;
    for (const auto [i, cardName] : ctx().pendingTalonReveal | rv::enumerate) {
        const auto pos = Vector2Lerp(fromPositions.at(i), positions.at(i), easedProgress);
        if (showCenterShine) {
            const auto elapsed = static_cast<float>(ctx().window.GetTime() - shineStartTime) * talonCenterShineSpeed;
            drawCardShineEffect(getCard(cardName), pos, WHITE, elapsed);
        } else {
            drawCardFace(getCard(cardName), {pos.x, pos.y, CardWidth, CardHeight});
        }
    }
}

#define PREF_GUI_PROPERTY(PREF_PREFIX, PREF_STATE)                                                                     \
    std::invoke([&] {                                                                                                  \
        switch (PREF_STATE) {                                                                                          \
        case STATE_NORMAL: return PREF_PREFIX##_COLOR_NORMAL;                                                          \
        case STATE_DISABLED: return PREF_PREFIX##_COLOR_DISABLED;                                                      \
        case STATE_PRESSED: return PREF_PREFIX##_COLOR_PRESSED;                                                        \
        case STATE_FOCUSED: return PREF_PREFIX##_COLOR_FOCUSED;                                                        \
        }                                                                                                              \
        std::unreachable();                                                                                            \
    })

[[nodiscard]] constexpr auto isBidDisabled(
    const std::string_view bid,
    const std::string_view myBid,
    const std::size_t rank,
    const std::size_t currentRank,
    const bool finalBid) noexcept -> bool
{
    const auto myFirstBid = std::empty(myBid);
    return (bid == PREF_PASS and finalBid) // Pass final bid
        or (bid == PREF_NINE_WT and finalBid) // Nine WT not allowed as final bid
        or (bid != PREF_PASS and currentRank != AllRanks and currentRank >= rank) // Rank restriction
        or (bid == PREF_MISER and not myFirstBid and myBid != PREF_MISER) // Miser first bid restrictions
        or (bid == PREF_MISER_WT
            and not myFirstBid
            and myBid != PREF_MISER
            and myBid != PREF_MISER_WT) // Miser WT first bid restrictions
        or ((myBid == PREF_MISER or myBid == PREF_MISER_WT)
            and finalBid
            and bid != myBid) // Final bid restrictions for Miser/Miser WT
        or ((myBid == PREF_MISER or myBid == PREF_MISER_WT) // Non-final bid restrictions for Miser/Miser WT
            and not finalBid
            and bid != PREF_MISER_WT
            and bid != PREF_PASS)
        or ((myBid == PREF_NINE_WT) and finalBid and (bid == PREF_NINE_WT or bid == PREF_PASS));
}

auto drawRankAndSuitText(
    const std::string_view text,
    const r::Font& font,
    const float fontSize,
    const r::Vector2& pos,
    const r::Color rankColor,
    const r::Color suitColor) -> void
{
    if (std::size(text) < 2) [[unlikely]] { return; }
    const auto [rankText, suitText] = text.starts_with(PREF_TEN)
        ? std::pair{std::string{text.substr(0, 2)}, std::string{text.substr(2)}}
        : std::pair{std::string{text.substr(0, 1)}, std::string{text.substr(1)}};
    const auto rankSize = font.MeasureText(rankText, fontSize, FontSpacing);
    font.DrawText(rankText, pos, fontSize, FontSpacing, rankColor);
    font.DrawText(suitText, {pos.x + rankSize.x, pos.y}, fontSize, FontSpacing, suitColor);
}

auto sendBid(const std::string& bid, const bool finalBid, const std::size_t rank) -> void
{
    if (not(finalBid ? sendDiscardTalon(bid) : sendBidding(bid))) { return; }
    auto& player = ctx().myPlayer();
    const auto decisionId = showSeatDecision(player, SeatDecision::Kind::Bid, bid);
    ctx().gameInput.undo.insert_or_assign(
        finalBid ? "DiscardTalon" : "Bidding", [before = ctx().bidding, ownBid = player.bid, decisionId] {
            auto& menu = ctx().bidding;
            menu.isVisible = before.isVisible;
            menu.bid = before.bid;
            menu.playerId = before.playerId;
            menu.rank = before.rank;
            ctx().myPlayer().bid = ownBid;
            undoSeatDecision(ctx().myPlayer(), decisionId);
        });
    if (bid != PREF_PASS or ctx().bidding.rank == AllRanks) {
        ctx().bidding.bid = bid;
        ctx().bidding.playerId = ctx().myPlayerId;
    }
    player.bid = bid;
    if (bid != PREF_PASS) { ctx().bidding.rank = rank; }
    ctx().bidding.isVisible = false;
}

auto drawOddsPill(
    const std::string& text,
    const r::Vector2 center,
    float fontSize,
    const bool best,
    const float padY,
    const float maxWidth) -> void
{
    auto spacing = FontSpacing;
    auto size = ctx().fontS.MeasureText(text, fontSize, spacing);
    const auto maxTextWidth = maxWidth - 8.f; // keep at least a little room on either side
    if (size.x > maxTextWidth) {
        const auto scale = maxTextWidth / size.x;
        fontSize *= scale;
        spacing *= scale;
        size = ctx().fontS.MeasureText(text, fontSize, spacing);
    }
    const auto padX = std::clamp((maxWidth - size.x) * 0.5f, 0.f, 12.f);
    const auto w = size.x + padX * 2.f;
    const auto h = size.y + padY * 2.f;
    const auto rect = r::Rectangle{center.x - w * 0.5f, center.y - h * 0.5f, w, h};
    const auto baseFill = getGuiColor(BUTTON, BASE_COLOR_NORMAL);
    const auto fill = best ? r::Color{ColorAlphaBlend(baseFill, Fade(greenColor(), 0.24f), WHITE)} : baseFill;
    const auto border = best ? greenColor() : getGuiColor(BUTTON, BORDER_COLOR_NORMAL);
    smooth::fillRoundedRectangle(rect, 0.45f, fill);
    smooth::strokeRoundedRectangle(rect, 0.45f, 2.f, border);
    const auto ink = best ? contrastingInk(greenColor(), fill, 3.5f) : textColorOn(fill);
    ctx().fontS.DrawText(text, {rect.x + padX, rect.y + padY}, fontSize, spacing, ink);
}

[[nodiscard]] auto oddsAboveCardsPos() -> r::Vector2
{ return {VirtualW * 0.5f, VirtualH - CardHeight - MyCardBorderMarginY - CardHeight / 10.f - 58.f}; }

struct OddsCaptionItem {
    std::string text;
    bool best{};
};

auto drawOddsCaptionRows(const std::vector<OddsCaptionItem>& items, const r::Vector2 center) -> void
{
    if (items.empty()) { return; }
    // Keep explanations at the usual caption size. Long ties flow upwards, away from the controls and card badges.
    static constexpr auto MaxRowWidth = VirtualW * 0.70f;
    static constexpr auto Gap = 10.f;
    static constexpr auto PadY = 5.f;
    const auto fontSize = ctx().fontSizeS() * 0.88f;
    const auto widths
        = items
        | rv::transform([&](const OddsCaptionItem& item) {
              return std::min(MaxRowWidth, ctx().fontS.MeasureText(item.text, fontSize, FontSpacing).x + 24.f);
          })
        | rng::to_vector;
    auto y = center.y;
    for (auto end = items.size(); end > 0U;) {
        auto begin = end - 1U;
        auto rowWidth = widths[begin];
        while (begin > 0U and rowWidth + Gap + widths[begin - 1U] <= MaxRowWidth) { rowWidth += Gap + widths[--begin]; }
        auto x = center.x - rowWidth * 0.5f;
        for (auto i = begin; i < end; ++i) {
            const auto w = widths[i];
            drawOddsPill(items[i].text, {x + w * 0.5f, y}, fontSize, items[i].best, PadY, w);
            x += w + Gap;
        }
        y -= fontSize + PadY * 2.f + Gap;
        end = begin;
    }
}

auto drawOddsSummary(const GameText caption, const OddsReasons& reasons, const r::Vector2 center) -> void
{
    auto items = std::vector<OddsCaptionItem>{};
    if (caption != GameText::None) { items.push_back({ctx().localizeText(caption)}); }
    for (const auto& [reason, labels] : reasons.groups) {
        if (reason == GameText::None) { continue; }
        const auto why = ctx().localizeText(reason);
        auto text = reasons.groups.size() == 1U ? why : fmt::format("{}: {}", labels, why);
        items.push_back({std::move(text), true});
    }
    drawOddsCaptionRows(items, center);
}

auto drawTalonOddsSummary(const DecisionOddsState& odds) -> void
{
    const auto withReason = [](std::string caption, const DecisionOddsOptionState& option) {
        const auto reason = oddsReasonText(option.reason);
        if (reason != GameText::None) { caption += fmt::format(" — {}", ctx().localizeText(reason)); }
        return caption;
    };
    auto items = std::vector<OddsCaptionItem>{};
    if (not odds.recommendedDiscard.empty()) {
        const auto isContract = [](const DecisionOddsOptionState& option) {
            return option.best and option.key != PREF_PASS and rng::contains(BidsRank, std::string_view{option.key});
        };
        const auto* option = findDecisionOddsOption(odds, odds.recommendedDiscardContract);
        if (not option or not isContract(*option)) {
            // An older server may not name which contract goes with the pair.
            const auto it = rng::find_if(odds.options, isContract);
            option = it == odds.options.end() ? nullptr : &*it;
        }
        if (option) {
            auto caption = fmt::format(
                "{}: {} {}%",
                ctx().localizeText(GameText::OddsRecommendedDiscard),
                ctx().localizeBid(option->key),
                option->percent);
            items.push_back({withReason(std::move(caption), *option)});
        }
    }
    if (canChooseDownThree()) {
        if (const auto* option = findDecisionOddsOption(odds, PREF_PASS); option and option->best) {
            items.push_back({withReason(ctx().localizeText(GameText::OddsDownThreeBest), *option), true});
        }
    }
    drawOddsCaptionRows(items, oddsAboveCardsPos());
}

auto drawOddsCalculatingPill(const r::Vector2 center, const float fontSize, const float padY) -> void
{
    const auto text = ctx().localizeText(GameText::OddsCalculating);
    const auto size = ctx().fontS.MeasureText(text, fontSize, FontSpacing);
    static constexpr auto padX = 12.f;
    const auto dotGap = fontSize * 0.45f;
    const auto dotRadius = std::max(2.f, fontSize * 0.14f);
    const auto dotsWidth = dotGap * 2.f + dotRadius * 2.f + 10.f;
    const auto w = size.x + dotsWidth + padX * 2.f;
    const auto h = size.y + padY * 2.f;
    const auto rect = r::Rectangle{center.x - w * 0.5f, center.y - h * 0.5f, w, h};
    const auto fill = getGuiColor(BUTTON, BASE_COLOR_NORMAL);
    const auto border = getGuiColor(BUTTON, BORDER_COLOR_NORMAL);
    smooth::fillRoundedRectangle(rect, 0.45f, fill);
    const auto now = ctx().window.GetTime();
    static constexpr auto borderThick = 2.f;
    const auto half = borderThick * 0.5f;
    const auto radius = smooth::cornerRadius(rect, 0.45f);
    const auto borderRect
        = r::Rectangle{rect.x - half, rect.y - half, rect.width + borderThick, rect.height + borderThick};
    drawBorderTrail(smooth::roundedRectanglePoints(borderRect, radius + half), borderThick, border, now);
    const auto ink = textColorOn(fill);
    ctx().fontS.DrawText(text, {rect.x + padX, rect.y + padY}, fontSize, FontSpacing, ink);
    const auto dotsStartX = rect.x + padX + size.x + 10.f + dotRadius;
    const auto dotY = rect.y + rect.height * 0.5f;
    for (int i = 0; i < 3; ++i) {
        const auto phase = std::sin(static_cast<float>(now) * 5.f - static_cast<float>(i) * 1.1f);
        const auto alpha = 0.25f + 0.75f * (0.5f + 0.5f * phase);
        smooth::fillCircle({dotsStartX + static_cast<float>(i) * dotGap, dotY}, dotRadius, Fade(ink, alpha));
    }
}

auto drawDecisionOddsStatus(const r::Vector2 center, const float fontSize, const float padY) -> void
{
    if (not isDecisionOddsActive()
        or ctx().stage == GameStage::UNKNOWN
        or ctx().turnActionSeen
        or ctx().isGameFreezed
        or ctx().isGameOver
        or gameActionBlocked()
        or isOfferPending()
        or isInitialDealAnimating()
        or not(isMyTurn() or isMyTurnOnBehalfOfSomeone())) {
        return;
    }
    // The server may queue evaluations, so elapsed time alone doesn't mean the odds failed.
    if (ctx().decisionOdds.unavailable) {
        drawOddsCaption(GameText::OddsUnavailable, center, fontSize, padY);
    } else {
        drawOddsCalculatingPill(center, fontSize, padY);
    }
}

auto drawDecisionOddsStatusAboveCards() -> void
{ drawDecisionOddsStatus(oddsAboveCardsPos(), ctx().fontSizeS() * 0.88f); }

auto drawOddsCaption(const GameText textId, const r::Vector2 center, const float fontSize, const float padY) -> void
{
    if (textId == GameText::None) { return; }
    const auto size = fontSize > 0.f ? fontSize : ctx().fontSizeS() * 0.88f;
    drawOddsPill(ctx().localizeText(textId), center, size, false, padY);
}

auto drawBiddingMenu() -> void
{
    if (not ctx().bidding.isVisible or isInitialDealAnimating()) { return; }
    const auto actionsDisabled = gameActionBlocked() or ctx().talonDiscardPopUp.isVisible;
    const auto blocksClick = not sceneOwnsMouse() or gameActionReleaseBlocked();
    const auto finalBid = (std::size(ctx().discardedTalon) == 2) or (ctx().stage == WITHOUT_TALON);
    auto enabled = BidTable | rv::join | rv::filter([&](const std::string_view bid) {
                       return not std::empty(bid)
                           and not isBidDisabled(bid, ctx().myPlayer().bid, bidRank(bid), ctx().bidding.rank, finalBid);
                   });
    if (not actionsDisabled and rng::distance(enabled) == 1U and not(finalBid and isDownThreeOffered())) {
        const auto bid = std::string{rng::back(enabled)};
        sendBid(bid, finalBid, bidRank(bid));
        return;
    }
    const auto* odds = actionsDisabled ? nullptr : activeDecisionOdds();
    const auto oddsMode = isDecisionOddsActive();
    const auto bidFontSize = oddsMode ? ctx().fontSizeM() * 0.82f : ctx().fontSizeM();
    auto reasons = OddsReasons{};
    for (int r = 0; r < BidRows; ++r) {
        for (int c = 0; c < BidCols; ++c) {
            const auto& bid = BidTable[static_cast<std::size_t>(r)][static_cast<std::size_t>(c)];
            if (std::empty(bid)) { continue; }
            const auto rank = bidRank(bid);
            const auto bidDisabled = isBidDisabled(bid, ctx().myPlayer().bid, rank, ctx().bidding.rank, finalBid);
            auto state = actionsDisabled or bidDisabled ? GuiState{STATE_DISABLED} : GuiState{STATE_NORMAL};
            const auto pos = r::Vector2{
                BidOriginX + static_cast<float>(c) * (BidCellW + BidGap), //
                BidOriginY + static_cast<float>(r) * (BidCellH + BidGap)};
            const auto cell = r::Rectangle{pos, {BidCellW, BidCellH}};
            const auto clicked = std::invoke([&] {
                if (blocksClick or (state == STATE_DISABLED) or not r::Mouse::GetPosition().CheckCollision(cell)) {
                    return false;
                }
                state = r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON) ? STATE_PRESSED : STATE_FOCUSED;
                return r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON);
            });
            const auto* opt = (odds and state != STATE_DISABLED) ? findDecisionOddsOption(*odds, bid) : nullptr;
            const auto textColor = getGuiColor(BUTTON, PREF_GUI_PROPERTY(TEXT, state));
            const auto baseFill = getGuiColor(BUTTON, PREF_GUI_PROPERTY(BASE, state));
            const auto fill = (opt and opt->best)
                ? r::Color{ColorAlphaBlend(baseFill, Fade(greenColor(), 0.16f), WHITE)}
                : baseFill;
            const auto border
                = (opt and opt->best) ? greenColor() : getGuiColor(BUTTON, PREF_GUI_PROPERTY(BORDER, state));
            drawRoundedButtonSurface(cell, fill, border);
            const auto showPassRound = bid == PREF_PASS
                and ctx().bidding.passRound > 0
                and rng::all_of(players() | rv::transform(&Player::bid), [](const std::string_view playerBid) {
                                           return std::empty(playerBid) or playerBid == PREF_PASS;
                                       });
            auto text = std::string{ctx().localizeBid(bid)};
            if (showPassRound) {
                text += prettifyNumber(ctx().bidding.passRound + (ctx().bidding.passRound < 3 ? 1 : 0));
            }
            const auto reserveOddsRow = oddsMode and not bidDisabled;
            auto textSize = ctx().fontM.MeasureText(text, bidFontSize, FontSpacing);
            const auto textX = cell.x + (cell.width - textSize.x) * 0.5f;
            const auto textY = (opt or reserveOddsRow) ? cell.y + 8.f : cell.y + (cell.height - textSize.y) * 0.5f;
            if (isRedSuit(text)) {
                const auto suitColor = state == STATE_DISABLED
                    ? contrastingInk(ColorAlphaBlend(fill, Fade(redColor(), 0.4f), WHITE), fill, 2.5f)
                    : contrastingInk(redColor(), fill, 3.f);
                drawRankAndSuitText(text, ctx().fontM, bidFontSize, {textX, textY}, textColor, suitColor);
            } else {
                ctx().fontM.DrawText(text, {textX, textY}, bidFontSize, FontSpacing, textColor);
            }
            if (opt) {
                reasons.add(*opt, text);
                const auto pctText = fmt::format("{}%", opt->percent);
                const auto pctFont = ctx().fontSizeS() * 0.85f;
                const auto pctSize = ctx().fontS.MeasureText(pctText, pctFont, FontSpacing);
                const auto pctColor
                    = opt->best ? contrastingInk(greenColor(), fill, 3.5f) : mutedTextColor(BUTTON, fill);
                ctx().fontS.DrawText(
                    pctText,
                    {cell.x + (cell.width - pctSize.x) * 0.5f, cell.y + cell.height - pctSize.y - 6.f},
                    pctFont,
                    FontSpacing,
                    pctColor);
            }
            if (clicked and (state != STATE_DISABLED)) {
                sendBid(std::string{bid}, finalBid, rank);
                return;
            }
        }
    }
    if (odds) {
        drawOddsSummary(oddsMeasureText(odds->measure), reasons, {VirtualW * 0.5f, BidOriginY - 30.f});
    } else if (not actionsDisabled) {
        drawDecisionOddsStatus({VirtualW * 0.5f, BidOriginY - 30.f}, ctx().fontSizeS() * 0.88f);
    }
}

// A decision of the table (whisting, how to play): a part of the scene, under the windows, which take the mouse over
// them
auto drawMenu(
    const auto& allButtons,
    const bool& isVisible,
    std::invocable<GameText> auto&& click,
    std::invocable<GameText> auto&& filterButton) -> void
{
    if (not isVisible) { return; }
    const auto actionsDisabled = gameActionBlocked();
    const auto blocksClick = not sceneOwnsMouse() or gameActionReleaseBlocked();
    static constexpr auto cellH = layout::PrimaryH;
    static constexpr auto gap = layout::Gap;
    // all as wide as the widest of the choices, a usual button at least
    auto cellW = layout::ButtonW;
    for (const GameText name : allButtons) {
        const auto text = upperText(ctx().localizeText(name));
        cellW = std::max(cellW, ctx().fontM.MeasureText(text, ctx().fontSizeM(), FontSpacing).x + layout::Pad * 2.f);
    }
    auto buttons = allButtons | rv::filter(filterButton);
    const auto buttonsCount = rng::distance(buttons);
    const auto menuW = static_cast<float>(buttonsCount) * cellW + static_cast<float>(buttonsCount - 1) * gap;
    const auto originX = (VirtualW - menuW) * 0.5f;
    const auto originY = (VirtualH - cellH) * 0.5f;
    const auto* odds = actionsDisabled ? nullptr : activeDecisionOdds();
    const auto menuKey = [](const GameText buttonName) -> std::string_view {
        const auto en = localizeText(buttonName, GameLang::English);
        if (en == PREF_TRUST) { return PREF_PASS; }
        if (en == PREF_CATCH or en == PREF_CHECK) { return PREF_WHIST; }
        return en;
    };
    auto reasons = OddsReasons{};
    for (auto&& [i, buttonName] : buttons | rv::enumerate) {
        auto state = actionsDisabled ? STATE_DISABLED : STATE_NORMAL;
        const auto pos = r::Vector2{originX + static_cast<float>(i) * (cellW + gap), originY};
        const auto rect = r::Rectangle{pos, {cellW, cellH}};
        const auto clicked = std::invoke([&] {
            if (blocksClick or not r::Mouse::GetPosition().CheckCollision(rect)) { return false; }
            state = r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON) ? STATE_PRESSED : STATE_FOCUSED;
            return r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON);
        });
        const auto* opt = odds ? findDecisionOddsOption(*odds, menuKey(buttonName)) : nullptr;
        const auto borderColor
            = (opt and opt->best) ? greenColor() : getGuiColor(BUTTON, PREF_GUI_PROPERTY(BORDER, state));
        const auto baseBg = getGuiColor(BUTTON, PREF_GUI_PROPERTY(BASE, state));
        const auto bgColor
            = (opt and opt->best) ? r::Color{ColorAlphaBlend(baseBg, Fade(greenColor(), 0.16f), WHITE)} : baseBg;
        const auto textColor = getGuiColor(BUTTON, PREF_GUI_PROPERTY(TEXT, state));
        drawRoundedButtonSurface(rect, bgColor, borderColor);
        const auto text = upperText(ctx().localizeText(buttonName));
        const auto textSize = ctx().fontM.MeasureText(text, ctx().fontSizeM(), FontSpacing);
        const auto textX = rect.x + (rect.width - textSize.x) * 0.5f;
        const auto textY = rect.y + (rect.height - textSize.y) * 0.5f;
        ctx().fontM.DrawText(text, {textX, textY}, ctx().fontSizeM(), FontSpacing, textColor);
        if (opt) {
            if (opt->best) { reasons.add(*opt, ctx().localizeText(buttonName)); }
            drawOddsPill(
                fmt::format("{}%", opt->percent),
                {rect.x + rect.width * 0.5f, rect.y + rect.height + 24.f},
                ctx().fontSizeS() * 0.9f,
                opt->best);
        }
        if (clicked) { click(buttonName); }
    }
    if (not isVisible) { return; }
    if (odds) {
        drawOddsSummary(oddsMeasureText(odds->measure), reasons, {VirtualW * 0.5f, originY - 30.f});
    } else if (not actionsDisabled) {
        drawDecisionOddsStatus({VirtualW * 0.5f, originY - 30.f}, ctx().fontSizeS() * 0.88f);
    }
}

[[nodiscard]] auto buildMiserCards(const std::vector<CardName>& remaining, const std::vector<CardName>& played)
    -> std::array<std::string, 36>
{
    static constexpr auto ranksShort
        = std::array<std::string_view, 8>{PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, "J", "Q", "K", "A"};
    static constexpr auto ranksLong = std::array<std::string_view, 8>{
        PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};
    static constexpr auto suitsShort = std::array<std::string_view, 4>{SpadeSign, ClubSign, DiamondSign, HeartSign};
    static constexpr auto suitsLong
        = std::array<std::string_view, 4>{PREF_SPADES, PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS};
    auto result = std::array<std::string, std::size(suitsLong) * (1 + std::size(ranksShort))>{};
    auto idx = 0uz;
    for (auto&& [shortSuit, longSuit] : rv::zip(suitsShort, suitsLong)) {
        result[idx++] = shortSuit;
        for (auto&& [shortRank, longRank] : rv::zip(ranksShort, ranksLong)) {
            const auto card = fmt::format("{}{}{}", longRank, PREF_OF_, longSuit);
            if (rng::contains(remaining, card)) {
                result[idx++] = shortRank;
            } else if (rng::contains(played, card)) {
                result[idx++] = fmt::format("{}*", shortRank);
            } else {
                idx++;
            }
        }
    }
    return result;
}

auto drawMiserCards() -> void
{
    if (not ctx().miserCardsPanel.isVisible) { return; }
    static const auto screenCenter = r::Vector2{VirtualW, VirtualH} * 0.5f;
    static const auto maxCellSize = ctx().fontM.MeasureText("10", ctx().fontSizeM(), FontSpacing);
    static const auto cellSize = maxCellSize.x * 1.1f;
    static const auto gap = cellSize * 0.2f;
    static constexpr auto cols = 9.f;
    static constexpr auto rows = 4.f;
    static const auto panelWidth = gap * (cols + 1.f) + cellSize * cols;
    static const auto panelHeight = gap * (rows + 1.f) + cellSize * rows;
    const auto startX = screenCenter.x - (panelWidth * 0.5f);
    const auto startY = BorderMargin;
    const auto panel = r::Rectangle{startX, startY, panelWidth, panelHeight};
    const auto cards = buildMiserCards(ctx().miserCardsPanel.remaining, ctx().miserCardsPanel.played);
    const auto cardsView
        = std::mdspan{std::data(cards), static_cast<std::size_t>(rows), static_cast<std::size_t>(cols)};
    roundedWindowUi::surface(panel, 15.f, getGuiColor(BACKGROUND_COLOR), getGuiColor(BUTTON, BORDER_COLOR_NORMAL));
    for (auto j = 0uz; j < cardsView.extent(0); ++j) {
        for (auto i = 0uz; i < cardsView.extent(1); ++i) {
            const auto pos = r::Vector2{
                startX + gap + ((cellSize + gap) * static_cast<float>(i)),
                startY + gap + ((cellSize + gap) * static_cast<float>(j))};
            const auto cell = r::Rectangle{pos, {cellSize, cellSize}};
            auto textCell = cardsView[static_cast<std::size_t>(j), static_cast<std::size_t>(i)];
            const auto isPlayed = textCell.ends_with('*');
            if (isPlayed) { textCell.pop_back(); }
            const auto state = std::empty(textCell) or isPlayed ? GuiState{STATE_DISABLED} : GuiState{STATE_NORMAL};
            if (i != 0) {
                drawRectangleWithBorder(
                    cell,
                    getGuiColor(BUTTON, PREF_GUI_PROPERTY(BASE, state)),
                    getGuiColor(BUTTON, PREF_GUI_PROPERTY(BORDER, state)));
            }
            if (not std::empty(textCell)) {
                const auto textSize = ctx().fontM.MeasureText(textCell, ctx().fontSizeM(), FontSpacing);
                const auto textPos = r::Vector2{
                    pos.x + (cellSize - textSize.x) * 0.5f, //
                    pos.y + (cellSize - textSize.y) * 0.5f};
                const auto textColor = (textCell == DiamondSign or textCell == HeartSign)
                    ? redColor()
                    : getGuiColor(BUTTON, PREF_GUI_PROPERTY(TEXT, state));
                ctx().fontM.DrawText(textCell, textPos, ctx().fontSizeM(), FontSpacing, textColor);
            }
        }
    }
}

auto drawWhistingOrMiserMenu() -> void
{
    const auto checkHalfWhist = [&](const GameText text) {
        return ctx().whisting.canHalfWhist ? text != GameText::Pass : text != GameText::HalfWhist;
    };
    const auto click = [&](GameText buttonName) {
        const auto choice = localizeText(buttonName, GameLang::English);
        const auto serverChoice = std::invoke([&] {
            if (choice == PREF_TRUST) { return std::string{PREF_PASS}; }
            if (choice == PREF_CATCH or choice == PREF_CHECK) { return std::string{PREF_WHIST}; }
            return std::string{choice};
        });
        if (not sendWhisting(serverChoice)) { return; }
        auto& player = ctx().myPlayer();
        const auto decisionId = showSeatDecision(player, SeatDecision::Kind::Whist, serverChoice);
        ctx().gameInput.undo.insert_or_assign(
            "Whisting", [before = ctx().whisting, ownChoice = player.whistingChoice, decisionId] {
                ctx().whisting.isVisible = before.isVisible;
                ctx().whisting.choice = before.choice;
                ctx().myPlayer().whistingChoice = ownChoice;
                undoSeatDecision(ctx().myPlayer(), decisionId);
            });
        ctx().whisting.isVisible = false;
        ctx().whisting.choice = serverChoice;
        player.whistingChoice = serverChoice;
    };
    if (isMiser()) {
        drawMenu(MiserButtons, ctx().whisting.isVisible, click, checkHalfWhist);
    } else if (isTenGame()) {
        drawMenu(TenGameButtons, ctx().whisting.isVisible, click, checkHalfWhist);
    } else {
        drawMenu(WhistingButtons, ctx().whisting.isVisible, click, checkHalfWhist);
    }
    static const auto& font = ctx().fontL;
    static const auto fontSize = ctx().fontSizeL();
    static const auto playerNameOrGameOverFontSize = fontSize * 0.6f;
    static const auto pos = r::Vector2{VirtualW * 0.5f, BorderMargin + fontSize * 0.5f};
    const auto bids = players() | rv::transform(&Player::bid);
    const auto ranks = bids
        | rv::filter(notEqualTo(PREF_PASS))
        | rv::filter(notEqualTo(""))
        | rv::transform(&bidRank)
        | rng::to_vector;
    const auto bid = std::empty(ranks) ? ctx().bidding.bid : BidsRank[rng::max(ranks)];
    const auto playerName = (std::empty(bid) or std::empty(ctx().bidding.playerId))
        ? std::string{}
        : ctx().player(ctx().bidding.playerId).name;
    const auto isPassGame = isAllPassGame();
    const auto bidText = isPassGame and ctx().bidding.passRound != 0
        ? ctx().localizeText(GameText::Passing) + prettifyNumber(ctx().bidding.passRound)
        : std::string{ctx().localizeBid(bid)};
    const auto headerEmphasis = std::invoke([&] {
        if (std::empty(bidText) or std::empty(ctx().bidding.playerId)) { return 0.f; }
        const auto* decision = activeSeatDecision(ctx().player(ctx().bidding.playerId));
        return decision and decision->kind == SeatDecision::Kind::Bid ? seatDecisionEmphasis(decision) : 0.f;
    });
    const auto drawBidHeader = [&](const std::string& prefix) {
        if (std::empty(bidText) and std::empty(prefix)) { return; }
        const auto prefixSize = font.MeasureText(prefix, playerNameOrGameOverFontSize, FontSpacing);
        const auto bidSize = font.MeasureText(bidText, fontSize, FontSpacing);
        const auto totalW = prefixSize.x + bidSize.x;
        const auto startX = pos.x - totalW * 0.5f;
        const auto prefixPos = r::Vector2{startX, pos.y - prefixSize.y * 0.5f};
        const auto bidPos = r::Vector2{startX + prefixSize.x, pos.y - bidSize.y * 0.5f};
        const auto top = std::min(prefixPos.y, bidPos.y);
        const auto bottom = std::max(prefixPos.y + prefixSize.y, bidPos.y + bidSize.y);
        const auto highlight = drawDecisionHighlight({startX, top, totalW, bottom - top}, headerEmphasis);
        if (not std::empty(prefix)) {
            font.DrawText(prefix, prefixPos, playerNameOrGameOverFontSize, FontSpacing, highlight.textColor);
        }
        if (isRedSuit(bidText)) {
            drawRankAndSuitText(bidText, font, fontSize, bidPos, highlight.textColor, highlight.redSuitColor);
        } else {
            font.DrawText(bidText, bidPos, fontSize, FontSpacing, highlight.textColor);
        }
    };
    if (ctx().miserCardsPanel.isVisible) { return; }
    if (ctx().isGameOver) {
        const auto gameOverText = ctx().localizeText(GameText::GameOver);
        withGuiFont(font, [&] {
            withGuiStyle(DEFAULT, TEXT_SIZE, static_cast<int>(playerNameOrGameOverFontSize), [&] {
                drawGuiLabelCentered(gameOverText, pos);
            });
        });
    } else if (not std::empty(playerName) and not isPassGame) {
        drawBidHeader(fmt::format("{} ", playerName));
    } else {
        drawBidHeader({});
    }
}

auto drawHowToPlayMenu() -> void
{
    drawMenu(
        HowToPlayButtons,
        ctx().howToPlay.isVisible,
        [&](auto buttonName) {
            const auto choice = std::string{localizeText(buttonName, GameLang::English)};
            if (not sendHowToPlay(choice)) { return; }
            playDecisionSound(UiSound::Select);
            ctx().gameInput.undo.insert_or_assign(
                "HowToPlay", [before = ctx().howToPlay, ownChoice = ctx().myPlayer().howToPlayChoice] {
                    ctx().howToPlay = before;
                    ctx().myPlayer().howToPlayChoice = ownChoice;
                });
            ctx().howToPlay.isVisible = false;
            ctx().howToPlay.choice = choice;
            ctx().myPlayer().howToPlayChoice = choice;
        },
        []([[maybe_unused]] const GameText _) { return true; });
}

[[nodiscard]] auto isTalonDiscardSelected(const CardNameView name) -> bool
{ return rng::contains(ctx().discardedTalon, name); }

auto removeCardsFromHand(Player& player, const std::vector<CardNameView>& cardNames) -> void
{
    auto nextLastTrickOrTalon = std::vector<CardNameView>{};
    for (const auto name : cardNames) {
        const auto it = rng::find_if(player.hand, [&](const Card* card) { return card->name == name; });
        if (it == player.hand.end()) { continue; }
        ctx().cardPositions.erase(name);
        player.hand.erase(it);
        nextLastTrickOrTalon.push_back(name);
    }
    setLastTrickOrTalon(std::move(nextLastTrickOrTalon));
}

auto handleTalonCardClick(std::list<const Card*>& hand) -> void
{
    if (not r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) { return; }
    const auto mousePos = r::Mouse::GetPosition();
    if (not sceneOwnsMouse()) { return; }
    const auto hit = [&](const Card* c) {
        return r::Rectangle{ctx().cardPositions[c->name], c->faceTexture().GetSize()}.CheckCollision(mousePos);
    };
    const auto reversed = hand | rv::reverse;
    if (const auto rit = rng::find_if(reversed, hit); rit != rng::cend(reversed)) {
        const auto it = std::next(rit).base();
        const auto cardName = (*it)->name;
        if (const auto selectedIt = rng::find(ctx().discardedTalon, cardName);
            selectedIt != rng::end(ctx().discardedTalon)) {
            ctx().discardedTalon.erase(selectedIt);
            if (std::size(ctx().discardedTalon) < 2 and not ctx().talonDiscardPopUp.isDownThreeTricks) {
                ctx().talonDiscardPopUp.isVisible = false;
            }
            return;
        }
        if (std::size(ctx().discardedTalon) >= 2) { return; }
        ctx().discardedTalon.push_back(cardName);
        if (std::size(ctx().discardedTalon) == 2) {
            ctx().talonDiscardPopUp.isVisible = true;
            ctx().talonDiscardPopUp.isDownThreeTricks = false;
        }
    }
}

[[nodiscard]] auto cardUnderPointer(const std::list<const Card*>& hand) -> const Card*
{
    const auto mousePos = r::Mouse::GetPosition();
    const auto hit = [&](const Card* c) {
        const auto pos = ctx().cardPositions.find(c->name);
        return pos != ctx().cardPositions.end()
            and r::Rectangle{pos->second, c->faceTexture().GetSize()}.CheckCollision(mousePos);
    };
    const auto reversed = hand | rv::reverse;
    const auto it = rng::find_if(reversed, hit);
    return it == rng::cend(reversed) ? nullptr : *it;
}

// The code point of a UTF-8 character
[[nodiscard]] constexpr auto codepointOf(const std::string_view character) -> int
{
    const auto byte = [&](const std::size_t i) { return static_cast<int>(static_cast<unsigned char>(character[i])); };
    const auto first = byte(0);
    if (first < 0x80) { return first; }
    const auto size = first >= 0xF0 ? 4uz : first >= 0xE0 ? 3uz : 2uz;
    auto codepoint = first & (0x7F >> size);
    for (auto i = 1uz; i < size; ++i) { codepoint = (codepoint << 6) | (byte(i) & 0x3F); }
    return codepoint;
}

[[nodiscard]] consteval auto codepoints(const auto&... characters)
{ return std::array{codepointOf(characters)...}; }

template<int First, int Last>
[[nodiscard]] consteval auto closedRange()
{
    auto result = std::array<int, Last - First + 1>{};
    std::iota(result.begin(), result.end(), First);
    return result;
}

template<std::size_t... Sizes>
[[nodiscard]] consteval auto concat(const std::array<int, Sizes>&... arrays)
{
    auto result = std::array<int, (Sizes + ...)>{};
    auto out = result.begin();
    ((out = rng::copy(arrays, out).out), ...);
    return result;
}

// The glyphs each font loads: raylib draws only these, any other character as `?`. Every list `loadFonts` passes to
// raylib is one of these constants.
inline constexpr auto TextCodepoints = concat(
    closedRange<0x20, 0x7E>(), // space..~
    closedRange<0x0410, 0x044F>(), // А..я
    codepoints( // clang-format off
        "Ё", "ё", "Ґ", "ґ", "Є", "є", "І", "і", "Ї", "ї", "è", "é",
        "♠", "♣", "♦", "♥", "’", "—", "“", "”", "«", "»", "→", "−", CheckMark, CrossMark, Ellipsis,
        PREF_SPADE, PREF_CLUB, PREF_HEART, PREF_DIAMOND, "×",
        PREF_NUMBER_01, PREF_NUMBER_02, PREF_NUMBER_03, PREF_NUMBER_04, PREF_NUMBER_05,
        PREF_NUMBER_06, PREF_NUMBER_07, PREF_NUMBER_08, PREF_NUMBER_09, PREF_NUMBER_10)); // clang-format on
// The cards of the game (`cardNameCodepoint`)
inline constexpr auto CardCodepoints = std::array{
#define PREF_X(PREF_CARD_NAME) PREF_CARD_NAME##_CARD,
    PREF_CARDS
#undef PREF_X
};
inline constexpr auto LargeTextCodepoints = concat(TextCodepoints, CardCodepoints);
inline constexpr auto ToolbarIconCodepoints = codepoints(
    ScoreSheetIcon,
    SettingsIcon,
    EnterFullScreenIcon,
    ExitFullScreenIcon,
    PhrasesIcon,
    ScoreboardIcon,
    LadderIcon,
    StatIcon,
    LogoutIcon,
    AbandonGameIcon,
    HandshakeIcon,
    RemoveFriendIcon,
    PauseIcon,
    MicOnIcon,
    MicOffIcon,
    VoiceOnIcon,
    VoiceOffIcon,
    VoiceVolumeIcon,
    LoginIcon,
    SignUpIcon,
    ProfileIcon,
    DeleteAccountIcon,
    TermsIcon,
    ConfirmIcon,
    AnnouncementIcon,
    WarningIcon,
    MaintenanceIcon,
    HourglassIcon,
    HourglassEndIcon);
inline constexpr auto ArrowIconCodepoints = std::array{LeftArrowIcon, RightArrowIcon, DownArrowIcon};
inline constexpr auto EyeIconCodepoints = codepoints(EyeSlashIcon, EyeIcon);
inline constexpr auto LeagueIconCodepoints = codepoints(LeagueIcon, DiamondLeagueIcon, ChampionIcon);
inline constexpr auto ClockIconCodepoints = codepoints(ClockIcon, StopwatchIcon, PauseIcon);
inline constexpr auto TimeIconCodepoints = codepoints(HourglassIcon, HourglassEndIcon);

// The fonts in index.data are subsets with only these glyphs, made by the build from the lists of src/glyphs/ (see
// client/CMakeLists.txt). The client doesn't compile when a list differs from the constants above.

// Not constexpr: a constant evaluation that gets here stops the build
auto malformedGlyphList() -> void
{
}

// The code points of a glyph list, sorted and unique: hex code points and ranges (`0410-044F`), separated by spaces;
// '#' starts a comment (the grammar of subset_font.py and of pyftsubset's --unicodes-file)
[[nodiscard]] constexpr auto parseGlyphList(const std::string_view text) -> std::vector<int>
{
    const auto digit = [](const char c) {
        if (c >= '0' and c <= '9') { return c - '0'; }
        if (c >= 'A' and c <= 'F') { return c - 'A' + 10; }
        if (c >= 'a' and c <= 'f') { return c - 'a' + 10; }
        return -1;
    };
    auto result = std::vector<int>{};
    auto i = 0uz;
    const auto number = [&] {
        const auto start = i;
        auto value = 0;
        for (; i < std::size(text) and digit(text[i]) >= 0; ++i) { value = value * 16 + digit(text[i]); }
        if (i == start) { malformedGlyphList(); }
        return value;
    };
    while (i < std::size(text)) {
        if (text[i] == '#') {
            while (i < std::size(text) and text[i] != '\n') { ++i; }
        } else if (text[i] == ' ' or text[i] == '\n' or text[i] == '\r' or text[i] == '\t') {
            ++i;
        } else {
            const auto first = number();
            auto last = first;
            if (i < std::size(text) and text[i] == '-') {
                ++i;
                last = number();
            }
            for (auto codepoint = first; codepoint <= last; ++codepoint) { result.push_back(codepoint); }
        }
    }
    std::ranges::sort(result);
    result.erase(std::ranges::unique(result).begin(), result.end());
    return result;
}

[[nodiscard]] constexpr auto sortedUnion(const std::initializer_list<std::span<const int>> lists) -> std::vector<int>
{
    auto result = std::vector<int>{};
    for (const auto list : lists) { result.insert(result.end(), list.begin(), list.end()); }
    std::ranges::sort(result);
    result.erase(std::ranges::unique(result).begin(), result.end());
    return result;
}

// The first code point of `of` that isn't in `in` (sorted), or 0
[[nodiscard]] constexpr auto firstNotIn(const std::vector<int>& of, const std::vector<int>& in) -> int
{
    const auto it
        = std::ranges::find_if(of, [&](const int codepoint) { return not std::ranges::binary_search(in, codepoint); });
    return it == std::ranges::end(of) ? 0 : *it;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wc23-extensions"
[[nodiscard]] constexpr auto textGlyphList() -> std::vector<int>
{
    static constexpr char list[] = {
#embed "glyphs/text.txt"
    };
    return parseGlyphList({list, sizeof(list)});
}

[[nodiscard]] constexpr auto iconGlyphList() -> std::vector<int>
{
    static constexpr char list[] = {
#embed "glyphs/icons.txt"
    };
    return parseGlyphList({list, sizeof(list)});
}
#pragma GCC diagnostic pop

[[nodiscard]] constexpr auto loadedText() -> std::vector<int>
{ return sortedUnion({TextCodepoints, LargeTextCodepoints}); }

[[nodiscard]] constexpr auto loadedIcons() -> std::vector<int>
{
    return sortedUnion(
        {ToolbarIconCodepoints,
         ArrowIconCodepoints,
         EyeIconCodepoints,
         LeagueIconCodepoints,
         ClockIconCodepoints,
         TimeIconCodepoints});
}

// A failure shows the code point (in decimal) that is missing
static_assert(firstNotIn(loadedText(), textGlyphList()) == 0, "a text font loads a glyph glyphs/text.txt lacks");
static_assert(firstNotIn(textGlyphList(), loadedText()) == 0, "glyphs/text.txt has a glyph no text font loads");
static_assert(firstNotIn(loadedIcons(), iconGlyphList()) == 0, "an icon font loads a glyph glyphs/icons.txt lacks");
static_assert(firstNotIn(iconGlyphList(), loadedIcons()) == 0, "glyphs/icons.txt has a glyph no icon font loads");

// An image of gray and alpha, transparent: the atlas of a font. Made in its format, not converted to it: raylib's
// conversion holds the image as floats meanwhile (16 bytes a pixel), more than the fixed memory has for a large atlas.
[[nodiscard]] auto grayAlphaImage(const int width, const int height) -> r::Image
{
    return r::Image{::Image{
        .data = MemAlloc(static_cast<unsigned>(width * height * 2)), // zeroed
        .width = width,
        .height = height,
        .mipmaps = 1,
        .format = PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA}};
}

// A font of a few icons, its glyphs in one row of the atlas. raylib guesses the size of an atlas by the area of the
// glyphs, and an icon is wider than a letter: of the shield, the gem and the crown in the size of a badge, the crown
// didn't fit and was dropped ("Failed to package character").
[[nodiscard]] auto loadIconFont(const std::string& path, const int size, std::span<int> codepoints) -> ::Font
{
    static constexpr auto Padding = 4; // as raylib's
    auto dataSize = 0;
    auto* const data = LoadFileData(path.c_str(), &dataSize);
    auto font = ::Font{};
    font.baseSize = size;
    font.glyphCount = static_cast<int>(std::ssize(codepoints));
    font.glyphPadding = Padding;
    font.glyphs = LoadFontData(data, dataSize, size, std::data(codepoints), font.glyphCount, FONT_DEFAULT);
    UnloadFileData(data);
    if (font.glyphs == nullptr) {
        PREF_E("{} can't be loaded: its icons are drawn as raylib's default font has them, `?`", path);
        return GetFontDefault();
    }
    const auto glyphs = std::span{font.glyphs, static_cast<std::size_t>(font.glyphCount)};
    auto width = 0;
    auto height = 0;
    for (const auto& glyph : glyphs) {
        width += glyph.image.width + 2 * Padding;
        height = std::max(height, glyph.image.height + 2 * Padding);
    }
    // gray and alpha: white, the coverage of the glyph as the alpha, as raylib makes it
    auto atlas = grayAlphaImage(std::max(width, 1), std::max(height, 1));
    auto* const pixels = static_cast<unsigned char*>(atlas.data);
    font.recs = static_cast<::Rectangle*>(MemAlloc(static_cast<unsigned>(font.glyphCount) * sizeof(::Rectangle)));
    auto x = Padding;
    for (auto i = 0; const auto& glyph : glyphs) {
        const auto* const coverage = static_cast<const unsigned char*>(glyph.image.data);
        for (auto gy = 0; gy < glyph.image.height; ++gy) {
            for (auto gx = 0; gx < glyph.image.width; ++gx) {
                auto* const pixel = pixels + ((gy + Padding) * atlas.width + x + gx) * 2;
                pixel[0] = 255;
                pixel[1] = coverage[gy * glyph.image.width + gx];
            }
        }
        font.recs[i++]
            = {static_cast<float>(x),
               static_cast<float>(Padding),
               static_cast<float>(glyph.image.width),
               static_cast<float>(glyph.image.height)};
        x += glyph.image.width + 2 * Padding;
    }
    font.texture = LoadTextureFromImage(atlas);
    return font;
}

// The glyphs of the fonts are rasterized at the scale of the window (`FontSource::rasterSize`), so that a glyph is
// drawn a pixel of its atlas to a pixel of the screen (`prefDrawTextCodepoint`), neither squeezed nor stretched; not
// above this one: the atlases of a larger one would take too much of the memory, which is fixed.
inline constexpr auto MaxFontScale = 1.5f;

// A glyph of a small font is rasterized in phases, shifted by a fraction of a pixel each, and drawn in the one of the
// fraction of the pixel its pen is at (`prefDrawTextCodepoint`): put on whole pixels without them, the glyphs move by
// up to half a pixel each, and the gaps between them are uneven. A browser does the same (subpixel positioning).
inline constexpr auto SubpixelPhases = 4;
inline constexpr auto MaxPhasedSize = 32; // pixels: above, the half pixel is a small part of a glyph

// The glyphs of a font rasterized for the screen (`rasterizeGlyphs`): in `atlas`, gray and alpha (white, the coverage
// as the alpha, as raylib makes it); by glyph and phase (`index * phases + phase`) where each one is in it, and its
// place from the pen, at the whole pixel before it, in pixels
struct GlyphRaster {
    int size{}; // in pixels of the screen
    int phases{};
    r::Image atlas;
    std::vector<::Rectangle> recs;
    std::vector<r::Vector2> offsets;
};

// The glyphs of a font as rasterized for the screen (`withRaster`), by the texture of the font: by glyph and phase,
// where each is in its atlas (in the units of the font's texture), and its size and its place from the pen in pixels
// of the screen
struct FontRaster {
    int size{}; // in pixels of the screen
    int phases{};
    bool isDrawn{}; // in the frame (`prefDrawTextCodepoint`): rasterized again for a new scale before the next one
    std::vector<::Rectangle> sources;
    std::vector<r::Vector2> sizes;
    std::vector<r::Vector2> offsets;
};

[[nodiscard]] auto fontRasters() -> std::map<unsigned int, FontRaster>&
{
    static auto rasters = std::map<unsigned int, FontRaster>{};
    return rasters;
}

[[nodiscard]] auto cardScale() -> float
{ return std::min(ctx().scale, 1.f); }

// The coverage of the glyphs of a font rasterized small, darker: glyphs of a few pixels are thin and pale, where a
// browser darkens its small text (stem darkening). Raised to a power, 0.7 at 12 pixels and below, 1 (unchanged) from
// 24 pixels.
[[nodiscard]] auto darkening(const int size) -> std::array<unsigned char, 256>
{
    const auto strength = std::clamp((24.f - static_cast<float>(size)) / 12.f, 0.f, 1.f);
    const auto exponent = 1.f - 0.3f * strength;
    auto curve = std::array<unsigned char, 256>{};
    for (auto i = 0uz; i < std::size(curve); ++i) {
        curve[i] = static_cast<unsigned char>(std::lround(255.f * std::pow(static_cast<float>(i) / 255.f, exponent)));
    }
    return curve;
}

// A font file opened by FreeType, kept: its data, which the face reads from
struct FreeTypeFace {
    std::vector<unsigned char> data;
    FT_Face face{};
    bool isFailed{}; // not opened, said once
};

[[nodiscard]] auto freeTypeFace(const std::string& path) -> FT_Face
{
    static auto library = [] {
        auto result = FT_Library{};
        if (const auto error = FT_Init_FreeType(&result); error != 0) {
            PREF_E("FreeType doesn't start (error {}): the text is drawn as raylib rasterizes it", error);
            return FT_Library{};
        }
        return result;
    }();
    static auto faces = std::map<std::string, FreeTypeFace>{};
    if (library == nullptr) { return nullptr; }
    auto& face = faces[path];
    if (face.face == nullptr and not face.isFailed) {
        auto dataSize = 0;
        auto* const data = LoadFileData(path.c_str(), &dataSize);
        if (data != nullptr) {
            face.data.assign(data, data + dataSize);
            UnloadFileData(data);
        }
        const auto error = data == nullptr
            ? FT_Err_Cannot_Open_Resource
            : FT_New_Memory_Face(
                  library, std::data(face.data), static_cast<FT_Long>(std::ssize(face.data)), 0, &face.face);
        if (error != 0) {
            PREF_E("FreeType can't open {} (error {}): its text is drawn as raylib rasterizes it", path, error);
            face.face = nullptr;
            face.isFailed = true;
        }
    }
    return face.face;
}

// The glyphs of the font of the file at `size` pixels, the height from its ascent to its descent (stb_truetype's
// pixel height, raylib's), in phases up to `MaxPhasedSize`, darkened (`darkening`), each apart in an atlas of rows.
// FreeType rasterizes them with light hinting: their heights fit the pixels, so the baseline, the x-height and the
// strokes across are sharp; their widths stay (fully hinted, they would no longer match the metrics, and the gaps
// would be uneven). Their places are raylib's: the box of the glyph, below the ascent. No atlas when the file isn't a
// font.
[[nodiscard]] auto rasterizeGlyphs(const std::string& path, const int size, const std::span<const int> codepoints)
    -> GlyphRaster
{
    static constexpr auto Padding = 2; // pixels apart: filtered when drawn at another size, they don't bleed
    const auto face = freeTypeFace(path);
    if (face == nullptr) { return {}; }
    const auto* const header = static_cast<const TT_HoriHeader*>(FT_Get_Sfnt_Table(face, FT_SFNT_HHEA));
    if (header == nullptr or header->Ascender <= header->Descender) {
        PREF_E("{} has no ascent and descent (the hhea table): not rasterized", path);
        return {};
    }
    const auto height = static_cast<float>(header->Ascender - header->Descender); // in the units of the font
    const auto em = static_cast<float>(size) * static_cast<float>(face->units_per_EM) / height;
    if (const auto error = FT_Set_Char_Size(face, 0, static_cast<FT_F26Dot6>(std::lround(em * 64.f)), 72, 72);
        error != 0) {
        PREF_E("FreeType can't size {} at {} pixels (error {}): not rasterized", path, size, error);
        return {};
    }
    const auto baseline = static_cast<int>(static_cast<float>(header->Ascender) * static_cast<float>(size) / height);
    const auto phases = size <= MaxPhasedSize ? SubpixelPhases : 1;
    const auto curve = darkening(size);
    struct Bitmap {
        int width{};
        int height{};
        std::vector<unsigned char> coverage;
    };
    auto bitmaps = std::vector<Bitmap>{};
    auto result = GlyphRaster{.size = size, .phases = phases, .atlas = {}, .recs = {}, .offsets = {}};
    auto area = 0;
    auto widest = 1;
    auto missing = 0; // glyphs the font lacks or FreeType can't load: blank
    for (const auto codepoint : codepoints) {
        // hinted once, rendered in each phase
        const auto index = FT_Get_Char_Index(face, static_cast<FT_ULong>(codepoint));
        auto hinted = FT_Glyph{};
        if (index != 0
            and FT_Load_Glyph(face, index, FT_LOAD_TARGET_LIGHT) == 0
            and face->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
            if (FT_Get_Glyph(face->glyph, &hinted) != 0) { hinted = nullptr; }
        }
        if (hinted == nullptr) { ++missing; }
        for (auto phase = 0; phase < phases; ++phase) {
            auto& bitmap = bitmaps.emplace_back();
            auto offset = r::Vector2{0.f, 0.f};
            auto rendered = hinted;
            auto shift = FT_Vector{phase * 64 / phases, 0}; // in 1/64 of a pixel
            if (hinted != nullptr and FT_Glyph_To_Bitmap(&rendered, FT_RENDER_MODE_LIGHT, &shift, false) == 0) {
                const auto* const glyph = reinterpret_cast<FT_BitmapGlyph>(rendered);
                const auto& pixels = glyph->bitmap;
                bitmap.width = static_cast<int>(pixels.width);
                bitmap.height = static_cast<int>(pixels.rows);
                bitmap.coverage.resize(static_cast<std::size_t>(bitmap.width * bitmap.height));
                for (auto y = 0; y < bitmap.height; ++y) {
                    for (auto x = 0; x < bitmap.width; ++x) {
                        bitmap.coverage[static_cast<std::size_t>(y * bitmap.width + x)]
                            = curve[pixels.buffer[y * pixels.pitch + x]];
                    }
                }
                offset = r::Vector2{static_cast<float>(glyph->left), static_cast<float>(baseline - glyph->top)};
                FT_Done_Glyph(rendered);
            }
            result.offsets.push_back(offset);
            area += (bitmap.width + Padding) * (bitmap.height + Padding);
            widest = std::max(widest, bitmap.width + Padding * 2);
        }
        if (hinted != nullptr) { FT_Done_Glyph(hinted); }
    }
    if (missing > 0) {
        PREF_W(
            "{} of the {} glyphs of {} at {} pixels aren't rasterized: blank",
            missing,
            std::size(codepoints),
            path,
            size);
    }
    // in rows, left to right, as wide as the square of their area
    const auto width = std::max(widest, static_cast<int>(std::ceil(std::sqrt(static_cast<float>(area)))));
    auto x = Padding;
    auto y = Padding;
    auto rowHeight = 0;
    for (const auto& bitmap : bitmaps) {
        if (x + bitmap.width + Padding > width) {
            x = Padding;
            y += rowHeight + Padding;
            rowHeight = 0;
        }
        result.recs.push_back(
            {static_cast<float>(x),
             static_cast<float>(y),
             static_cast<float>(bitmap.width),
             static_cast<float>(bitmap.height)});
        x += bitmap.width + Padding;
        rowHeight = std::max(rowHeight, bitmap.height);
    }
    result.atlas = grayAlphaImage(width, y + rowHeight + Padding);
    auto* const pixels = static_cast<unsigned char*>(result.atlas.data);
    for (auto i = 0; i < result.atlas.width * result.atlas.height; ++i) { pixels[i * 2] = 255; }
    for (const auto [bitmap, rec] : rv::zip(bitmaps, result.recs)) {
        for (auto by = 0; by < bitmap.height; ++by) {
            for (auto bx = 0; bx < bitmap.width; ++bx) {
                const auto at = (static_cast<int>(rec.y) + by) * width + static_cast<int>(rec.x) + bx;
                pixels[at * 2 + 1] = bitmap.coverage[static_cast<std::size_t>(by * bitmap.width + bx)];
            }
        }
    }
    return result;
}

// The font with the glyphs of `raster`, the same font rasterized for the screen: drawn and measured as the font, with
// its metrics (the advances, the offsets), so that the text is laid out the same at any scale, and kept for
// `prefDrawTextCodepoint`, which puts each glyph on whole pixels of the screen. The rectangles of the glyphs (of the
// first phase, for raylib) and the size of the atlas are scaled alike, which keeps where they are in it.
[[nodiscard]] auto withRaster(::Font font, const GlyphRaster& raster) -> ::Font
{
    const auto count = static_cast<std::size_t>(font.glyphCount);
    const auto phases = static_cast<std::size_t>(raster.phases);
    if (raster.atlas.data == nullptr or std::size(raster.recs) != count * phases) { return font; }
    auto texture = LoadTextureFromImage(raster.atlas);
    const auto ratio = static_cast<float>(font.baseSize) / static_cast<float>(raster.size);
    const auto width = std::max(1, static_cast<int>(std::lround(static_cast<float>(texture.width) * ratio)));
    const auto height = std::max(1, static_cast<int>(std::lround(static_cast<float>(texture.height) * ratio)));
    const auto scaleX = static_cast<float>(width) / static_cast<float>(texture.width);
    const auto scaleY = static_cast<float>(height) / static_cast<float>(texture.height);
    font.texture = texture; // the one before stays: `rasterizeFonts` keeps it
    font.texture.width = width;
    font.texture.height = height;
    auto kept = FontRaster{.size = raster.size, .phases = raster.phases, .sources = {}, .sizes = {}, .offsets = {}};
    for (const auto& rec : raster.recs) {
        kept.sources.push_back({rec.x * scaleX, rec.y * scaleY, rec.width * scaleX, rec.height * scaleY});
        kept.sizes.push_back({rec.width, rec.height});
    }
    kept.offsets = raster.offsets;
    for (auto i = 0uz; i < count; ++i) { font.recs[i] = kept.sources[i * phases]; }
    font.glyphPadding = 0;
    fontRasters().insert_or_assign(font.texture.id, std::move(kept));
    return font;
}

// The glyphs of a font rasterized for a size (`withRaster`), kept for the recent scales of the window (`KeptScales`):
// its texture and the rectangles of its glyphs in it
struct KeptRaster {
    ::Texture texture{};
    std::vector<::Rectangle> recs;
};

// What a font is made of, rasterized again for every scale of the window (`rasterizeFonts`), with the rasters of the
// recent scales, by size
struct FontSource {
    r::Font* font{};
    std::string path;
    int size{}; // in pixels of the virtual screen
    std::vector<int> codepoints;
    bool isIcons{}; // made by `loadIconFont`
    std::map<int, KeptRaster> rasters;

    // in pixels of the screen, at a scale of the window
    [[nodiscard]] auto rasterSize(const float scale) const -> int
    { return std::max(1, static_cast<int>(std::lround(static_cast<float>(size) * std::min(scale, MaxFontScale)))); }
};

[[nodiscard]] auto fontSources() -> std::vector<FontSource>&
{
    static auto sources = std::vector<FontSource>{};
    return sources;
}

// The glyphs of the fonts rasterized at the scale of the window (`FontSource::rasterSize`), at the start of a frame:
// those that the frame before drew, so that the frame of a new scale draws them as they are made for it (resampled,
// then put on whole pixels, they would jump), and of the others (rasterizing them all takes tens of milliseconds, too
// long for a frame of a resize) those that it drew as they were made for another scale, for the frames after. A raster
// kept for the scale
// (`KeptScales`) is taken at once. `all` rasterizes every font. The fonts keep their metrics (`loadFonts`), so the text
// is laid out the same.
auto rasterizeFonts(const bool all = false) -> void
{
    auto& rasters = fontRasters();
    auto isChanged = false;
    for (auto& source : fontSources()) {
        ::Font& font = *source.font; // in place: the font keeps its metrics, and takes the glyphs of the raster
        const auto size = source.rasterSize(frameScale());
        const auto it = rasters.find(font.texture.id);
        if (it == std::end(rasters) ? not all : it->second.size == size) { continue; }
        const auto count = static_cast<std::size_t>(font.glyphCount);
        if (const auto kept = source.rasters.find(size); kept != std::end(source.rasters)) {
            font.texture = kept->second.texture;
            std::ranges::copy(kept->second.recs, font.recs);
            isChanged = true;
            continue;
        }
        if (it != std::end(rasters) and not all and (not it->second.isDrawn or isResizing())) { continue; }
        const auto raster = rasterizeGlyphs(source.path, size, source.codepoints);
        if (raster.atlas.data == nullptr) { continue; } // not loaded: drawn as it is
        const auto before = font.texture;
        font = withRaster(font, raster);
        if (font.texture.id == before.id) { continue; }
        if (std::ranges::none_of(
                source.rasters, [&](const auto& kept) { return kept.second.texture.id == before.id; })) {
            UnloadTexture(before); // of the font as it is loaded, at its size in the virtual screen
        }
        SetTextureFilter(font.texture, TEXTURE_FILTER_BILINEAR); // drawn at other sizes too
        source.rasters.insert_or_assign(
            size, KeptRaster{.texture = font.texture, .recs = std::vector<::Rectangle>(font.recs, font.recs + count)});
        isChanged = true;
    }
    for (auto& [id, raster] : rasters) { raster.isDrawn = false; }
    if (isChanged) { setDefaultFont(); } // raygui's, with the texture of the font
}

// The glyphs of a font rasterized for a size it is drawn at other than its own (text made smaller to fit), in the
// pixels of that size on the screen: made when they are first drawn, kept for the recent scales of the window. The
// texture is of the size of the atlas, so the sources are in its pixels.
struct SizedRaster {
    ::Texture texture{}; // none when the glyphs couldn't be rasterized
    FontRaster raster;
    float windowScale{}; // the latest drawn at
};

[[nodiscard]] auto sizedRasters() -> std::map<std::pair<const FontSource*, int>, SizedRaster>&
{
    static auto rasters = std::map<std::pair<const FontSource*, int>, SizedRaster>{};
    return rasters;
}

[[nodiscard]] auto sizedRaster(const ::Font& font, const int size) -> const SizedRaster*
{
    const auto& sources = fontSources();
    const auto source = std::ranges::find_if(
        sources, [&](const FontSource& each) { return each.font->texture.id == font.texture.id; });
    if (source == std::end(sources)) { return nullptr; }
    if (isResizing() and not sizedRasters().contains({&*source, size})) { return nullptr; } // resampled meanwhile
    auto [it, isNew] = sizedRasters().try_emplace({&*source, size});
    auto& sized = it->second;
    if (isNew) {
        const auto glyphs = rasterizeGlyphs(source->path, size, source->codepoints);
        if (glyphs.atlas.data != nullptr
            and std::size(glyphs.recs) == std::size(source->codepoints) * static_cast<std::size_t>(glyphs.phases)) {
            sized.texture = LoadTextureFromImage(glyphs.atlas);
            SetTextureFilter(sized.texture, TEXTURE_FILTER_BILINEAR);
            sized.raster = FontRaster{
                .size = size, .phases = glyphs.phases, .sources = glyphs.recs, .sizes = {}, .offsets = glyphs.offsets};
            for (const auto& rec : glyphs.recs) { sized.raster.sizes.push_back({rec.width, rec.height}); }
        }
    }
    sized.windowScale = frameScale();
    return sized.texture.id == 0 ? nullptr : &sized;
}

// The rasters of the fonts of no recent scale of the window, but the ones drawn
auto forgetOldFontRasters() -> void
{
    std::erase_if(sizedRasters(), [](const auto& entry) {
        if (isRecentScale(entry.second.windowScale)) { return false; }
        if (entry.second.texture.id != 0) { UnloadTexture(entry.second.texture); }
        return true;
    });
    for (auto& source : fontSources()) {
        std::erase_if(source.rasters, [&](const auto& entry) {
            const auto& [size, kept] = entry;
            if (kept.texture.id == source.font->texture.id
                or std::ranges::any_of(
                    recentScales(), [&](const float scale) { return source.rasterSize(scale) == size; })) {
                return false;
            }
            fontRasters().erase(kept.texture.id);
            UnloadTexture(kept.texture);
            return true;
        });
    }
}

// Loads the fonts at their sizes in the virtual screen, once: their metrics, which lay the text out at any scale, with
// their glyphs rasterized for the window (`rasterizeFonts`)
auto loadFonts() -> void
{
    static constexpr auto FontSizeS = static_cast<int>(VirtualH / 54.f);
    static constexpr auto FontSizeM = static_cast<int>(VirtualH / 30.f);
    static constexpr auto FontSizeL = static_cast<int>(VirtualH / 11.25f);
    static constexpr auto FontSizeXL = static_cast<int>(VirtualH / 6.f);
    static constexpr auto FontSizeEye = static_cast<int>(FontSizeXL * 0.15f); // the size the eye is drawn in
    const auto fontPath = fonts("DejaVuSans.ttf");
    const auto fontAwesomePath
        = fonts("icons.ttf"); // the subset of Font Awesome, in TrueType outlines (client/CMakeLists.txt)
    fontSources().clear();
    // Only the constants of the glyph lists: the subsets have no other glyph
    const auto add = [&](r::Font& font, const std::string& path, const int size, const auto& list, const bool isIcons) {
        auto codepoints = std::vector<int>(std::begin(list), std::end(list));
        font = isIcons
            ? loadIconFont(path, size, codepoints)
            : LoadFontEx(path.c_str(), size, std::data(codepoints), static_cast<int>(std::ssize(codepoints)));
        fontSources().push_back(
            {.font = &font,
             .path = path,
             .size = size,
             .codepoints = std::move(codepoints),
             .isIcons = isIcons,
             .rasters = {}});
    };
    add(ctx().fontS, fontPath, FontSizeS, TextCodepoints, false);
    add(ctx().fontM, fontPath, FontSizeM, TextCodepoints, false);
    add(ctx().fontL, fontPath, FontSizeL, LargeTextCodepoints, false);
    // The icons in atlases of one row (`loadIconFont`): raylib's, sized by the area of the glyphs, can run out of room
    // for a wide icon (the eye didn't fit) and leave its rectangle uninitialized.
    add(ctx().fontAwesome, fontAwesomePath, FontSizeM - 1, ToolbarIconCodepoints, true);
    add(ctx().fontAwesomeXL, fontAwesomePath, FontSizeXL, ArrowIconCodepoints, true);
    add(ctx().fontEye, fontAwesomePath, FontSizeEye, EyeIconCodepoints, true);
    // the badges are 0.8 of the names they follow
    for (auto&& [font, size] : {std::pair{&ctx().fontLeagueS, FontSizeS}, std::pair{&ctx().fontLeagueM, FontSizeM}}) {
        add(*font,
            fontAwesomePath,
            static_cast<int>(std::lround(static_cast<float>(size) * 0.8f)),
            LeagueIconCodepoints,
            true);
    }
    add(ctx().fontClockIcons, fontAwesomePath, ClockIconSize, ClockIconCodepoints, true);
    // as the badge of the league, 0.8 of the text beside them
    add(ctx().fontTimeIcons,
        fontAwesomePath,
        static_cast<int>(std::lround(static_cast<float>(FontSizeS) * 0.8f)),
        TimeIconCodepoints,
        true);
    rasterizeFonts(true);
}

auto loadColorScheme(const std::string_view style) -> void
{
    // TODO: highlighted a loaded scheme at startup
    const auto name = style | ToLower | ToString;
    static constexpr auto colorSchemes
        = std::array{"dracula", "genesis", "amber", "dark", "cyber", "jungle", "lavanda", "bluish"};
    const auto stylePath = resources("styles", fmt::format("style_{}.rgs", name));
    GuiLoadStyle(stylePath.c_str());
    // the sizes are the same in every scheme (see `layout`)
    GuiSetStyle(LISTVIEW, SCROLLBAR_WIDTH, ScrollBarWidth);
    GuiSetStyle(LISTVIEW, LIST_ITEMS_HEIGHT, static_cast<int>(layout::ListRowH));
    GuiSetStyle(LISTVIEW, LIST_ITEMS_SPACING, static_cast<int>(layout::ListRowGap));
    ctx().settingsMenu.loadedColorScheme = name;
    ctx().settingsMenu.colorSchemeIdSelect = indexOf(colorSchemes, name);
    saveToLocalStorage("color_scheme", name);
}

auto loadDeck(const std::string_view deck) -> void
{
    const auto name = deck | ToLower | ToString;
    ctx().settingsMenu.loadedDeck = (name == "poker") ? "poker" : "atlas";
    ctx().settingsMenu.deckIdSelect = ctx().settingsMenu.loadedDeck == "atlas" ? 0 : 1;
    saveToLocalStorage("deck", ctx().settingsMenu.loadedDeck);
}

auto loadLang(const std::string_view lang) -> void
{
    // "alternative" is what the Russian language was called before, which a browser may still have saved.
    const auto name = std::invoke([&] {
        auto result = lang | ToLower | ToString;
        return result == "alternative" ? std::string{"russian"} : result;
    });
    static constexpr auto langs = std::array{"english", "ukrainian", "russian"};
    ctx().lang = std::invoke([&] {
        if (name == "ukrainian") { return pref::GameLang::Ukrainian; }
        if (name == "russian") { return pref::GameLang::Russian; }
        return pref::GameLang::English;
    });
    ctx().settingsMenu.loadedLang = name;
    ctx().settingsMenu.langIdSelect = indexOf(langs, name);
    saveToLocalStorage("language", name);
}

auto toggleMic() -> void
{
    ctx().microphone.isMuted = not ctx().microphone.isMuted;
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM({
        Module.prefAudio?.setMicMuted($0 !== 0);
    }, ctx().microphone.isMuted);
#pragma GCC diagnostic pop
    // clang-format on
    saveToLocalStorage(MicMutedStorageKey, ctx().microphone.isMuted ? "true" : "false");
}

inline constexpr auto VoiceToolbarButtons = 3; // speaker, microphone, volume

[[nodiscard]] auto toolbarButtonRect(const int index, const bool isBottom, const bool isRight) -> r::Rectangle
{
    assert(index >= 1);
    const auto i = static_cast<float>(index);
    return {
        isRight ? VirtualW - ToolbarButtonSize * i - BorderMargin - ToolbarButtonGap * (i - 1)
                : BorderMargin + (ToolbarButtonSize + ToolbarButtonGap) * (i - 1),
        isBottom ? VirtualH - ToolbarButtonSize - BorderMargin : BorderMargin,
        ToolbarButtonSize,
        ToolbarButtonSize};
}

auto drawToolbarButton(
    const int index,
    const char* icon,
    const std::string& tooltip,
    const UiSound sound,
    std::invocable auto&& onClick,
    const bool isBottom = true,
    const bool isRight = true) -> void
{
    const auto bounds = toolbarButtonRect(index, isBottom, isRight);
    if (sceneOwnsMouse() and r::Mouse::GetPosition().CheckCollision(bounds)) { ctx().tooltip = tooltip; }
    withGuiFont(ctx().fontAwesome, [&] {
        if (drawRoundedButton(bounds, icon, sound)) { std::invoke(std::forward<decltype(onClick)>(onClick)); }
    });
}

auto drawToolbarButton(
    const int index,
    const char* icon,
    const GameText tooltip,
    const UiSound sound,
    std::invocable auto&& onClick,
    const bool isBottom = true,
    const bool isRight = true) -> void
{
    drawToolbarButton(
        index, icon, ctx().localizeText(tooltip), sound, std::forward<decltype(onClick)>(onClick), isBottom, isRight);
}

// A toolbar button after the upper-left ones (pause, pressed while paused, to resume), with the quota in its tooltip.
// Who paused and the countdown are on the circle of that player (drawPauseMark). While the game is paused, a notice
// over the table tells it, in the style of those of the clock, and is a button as well: it resumes as the toolbar
// button does, with the cooldown until it may. It fades in as the pause begins and goes at once as it ends. The
// sitting-out dealer cannot pause or resume (the toolbar button stays disabled, and the notice is non-interactive).
auto drawGamePause() -> void
{
    auto& pause = ctx().gamePause;
    if (not pause.hasState or ctx().isGameOver) { return; }

    const auto now = ctx().window.GetTime();
    const auto isPaused = pause.id != 0;
    const auto isSittingOut = isDealer(ctx().myPlayerId);
    const auto isPauser = isPaused and ctx().myPlayerId == pause.pausedBy;
    const auto seconds
        = isPaused and not isPauser ? static_cast<int>(std::ceil(std::max(0.0, pause.resumeAt - now))) : 0;
    const auto available = not isSittingOut
        and ctx().ws
        and not pause.needsSnapshot
        and (isPaused ? seconds == 0 : pause.pausesLeft != 0);
    const auto format = [](const GameText key, const auto& value) {
        return fmt::format(fmt::runtime(ctx().localizeText(key)), value);
    };
    const auto action = isSittingOut ? ctx().localizeText(GameText::YouAreDealer)
        : not isPaused               ? ctx().localizeText(GameText::PauseGame)
        : seconds != 0               ? format(GameText::ResumeIn, seconds)
                                     : ctx().localizeText(GameText::ResumeGame);
    const auto quota = pause.pausesLeft == 0 ? ctx().localizeText(GameText::NoPausesLeft)
                                             : format(GameText::PausesLeft, pause.pausesLeft);
    const auto tooltip = fmt::format("{}\n{}", action, quota);
    const auto mouse = r::Mouse::GetPosition();
    const auto isPressed = r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON);

    auto pointsAtNotice = false;
    if (isPaused) {
        const auto shownFor = now - pause.since;
        const auto pauser = ctx().players.find(pause.pausedBy);
        drawNoticeBox(
            PauseIcon,
            ctx().localizeText(GameText::GamePaused),
            pauser != ctx().players.end() ? pauser->second.name : std::string{},
            shownFor,
            static_cast<float>(std::clamp(shownFor / 0.2, 0.0, 1.0)),
            [&](const r::Rectangle& box) {
                pointsAtNotice = sceneOwnsMouse() and mouse.CheckCollision(box);
                if (pointsAtNotice) {
                    ctx().tooltip = isSittingOut ? ctx().localizeText(GameText::YouAreDealer) : tooltip;
                }
                if (isSittingOut) { return pausePaint(STATE_NORMAL); }
                if (available and pointsAtNotice and isPressed) {
                    pause.pressedId = pause.id;
                    pause.isNoticePressed = true;
                }
                const auto isHeld = pause.pressedId == pause.id
                    and pause.isNoticePressed
                    and r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON);
                auto paint = pausePaint(
                    not available            ? STATE_DISABLED
                        : not pointsAtNotice ? STATE_NORMAL
                        : isHeld             ? STATE_PRESSED
                                             : STATE_FOCUSED);
                // the cooldown until this player may resume: the fill of the button comes from the left over the
                // disabled one, and the button is whole when it may be pressed
                if (seconds != 0 and pause.resumeWait > 0.0) {
                    paint.done = static_cast<float>(1.0 - std::max(0.0, pause.resumeAt - now) / pause.resumeWait);
                    paint.doneFill = pausePaint().fill;
                }
                return paint;
            },
            true);
    }

    // after the subscribed voice controls, or first when they are hidden
    const auto index = voiceAvailable() ? VoiceToolbarButtons + 1 : 1;
    const auto button = toolbarButtonRect(index, false, false);
    const auto pointsAtButton = sceneOwnsMouse() and mouse.CheckCollision(button);
    if (pointsAtButton) { ctx().tooltip = tooltip; }
    if (available and pointsAtButton and isPressed) {
        pause.pressedId = pause.id;
        pause.isNoticePressed = false;
    }
    const auto clicked = withGuiState(STATE_DISABLED, not available, [&] {
        return withGuiState(STATE_PRESSED, isPaused and available, [&] {
            return withGuiFont(ctx().fontAwesome, [&] { return drawRoundedButtonInput(button, PauseIcon); });
        });
    });
    if (r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON)) {
        const auto pressed = std::exchange(pause.pressedId, std::nullopt);
        // released where it was pressed: the notice, or the button
        const auto released = pause.isNoticePressed ? available and pointsAtNotice : clicked and pointsAtButton;
        if (released and pressed == pause.id) { sendGamePauseRequest(pause.id); }
    }
}

auto drawMenuButton(auto& menu, const int pos, const char* icon, const GameText tooltip, const bool isBottom = true)
    -> void
{
    withGuiState(STATE_PRESSED, menu.isVisible, [&] {
        drawToolbarButton(
            pos, icon, tooltip, menuSound(menu.isVisible), [&] { menu.isVisible = not menu.isVisible; }, isBottom);
    });
}

// The fullscreen of the page (the Fullscreen API) or of the browser (F11, its menu), which the page can't leave
enum class Fullscreen { None, Page, Browser };

[[nodiscard]] auto fullscreenMode() -> Fullscreen
{
    switch (EM_ASM_INT({
        if (document.fullscreenElement) { return 1; }
        const covers
            = Math.abs(window.innerWidth - screen.width) <= 1 && Math.abs(window.innerHeight - screen.height) <= 1;
        return covers || matchMedia("(display-mode: fullscreen)").matches ? 2 : 0;
    })) {
    case 1: return Fullscreen::Page;
    case 2: return Fullscreen::Browser;
    default: return Fullscreen::None;
    }
}

// The whole page goes fullscreen, not the canvas (raylib's `ToggleFullscreen`): the canvas fills the page and follows
// the size of the window, and raylib's state of the fullscreen misses the browser's own
auto drawFullScreenButton() -> void
{
    const auto mode = fullscreenMode();
    const auto isBrowser = mode == Fullscreen::Browser;
    withGuiState(STATE_DISABLED, isBrowser, [&] {
        drawToolbarButton(
            1,
            mode == Fullscreen::None ? EnterFullScreenIcon : ExitFullScreenIcon,
            mode == Fullscreen::None ? GameText::ToolbarEnterFullscreen
                : isBrowser          ? GameText::ToolbarBrowserFullscreen
                                     : GameText::ToolbarExitFullscreen,
            menuSound(mode != Fullscreen::None),
            [&] {
                if (mode == Fullscreen::Page) {
                    EM_ASM({ document.exitFullscreen().catch(function(){}); });
                } else {
                    EM_ASM({ document.documentElement.requestFullscreen().catch(function(){}); });
                }
            });
    });
}

// Pressed while the settings or the profile, their child, is open; a press closes either (the profile not while
// something is unanswered, as its close button)
auto drawSettingsButton() -> void
{
    auto& menu = ctx().settingsMenu;
    auto& profile = ctx().profileWindow;
    const auto state = profile.isVisible and profile.isPending() ? STATE_DISABLED : STATE_PRESSED;
    const auto isOpen = menu.isVisible or profile.isVisible;
    withGuiState(state, isOpen, [&] {
        drawToolbarButton(2, SettingsIcon, GameText::ToolbarSettings, menuSound(isOpen), [&] {
            if (profile.isVisible) {
                profile.hide();
            } else {
                menu.isVisible = not menu.isVisible;
            }
        });
    });
}

auto drawScoreboardButton() -> void
{ drawMenuButton(ctx().scoreboard, Scoreboard::ToolbarIndex, ScoreboardIcon, GameText::ToolbarScoreboard, false); }

auto drawScoreSheetButton() -> void
{ drawMenuButton(ctx().scoreSheet, 3, ScoreSheetIcon, GameText::ToolbarScoreSheet); }

auto drawPhrasesButton() -> void
{
    const auto isSittingOut = isDealer(ctx().myPlayerId);
    withGuiState(STATE_DISABLED, isSittingOut, [&] {
        withGuiState(STATE_PRESSED, not isSittingOut and ctx().phrasesMenu.isVisible, [&] {
            drawToolbarButton(
                4, PhrasesIcon, GameText::ToolbarPhrasesAndMessages, menuSound(ctx().phrasesMenu.isVisible), [&] {
                    ctx().phrasesMenu.isVisible = not ctx().phrasesMenu.isVisible;
                });
        });
    });
    if (isSittingOut
        and sceneOwnsMouse()
        and r::Mouse::GetPosition().CheckCollision(toolbarButtonRect(4, true, true))) {
        ctx().tooltip = fmt::format(
            "{}\n{}",
            ctx().localizeText(GameText::ToolbarPhrasesAndMessages),
            ctx().localizeText(GameText::YouAreDealer));
    }
}

[[nodiscard]] auto offerToolbarIndex() -> int
{ return phrasesAvailable() ? 5 : 4; }

auto drawHandshakeOfferButton(const GameText ruleRestriction) -> void
{
    const auto index = offerToolbarIndex();
    if (isDownThreeOffered()) {
        const auto isDisabled = not canChooseDownThree();
        const auto& popUp = ctx().talonDiscardPopUp;
        static constexpr auto IsBottom = true;
        static constexpr auto IsRight = true;
        withGuiState(STATE_DISABLED, isDisabled, [&] {
            withGuiState(STATE_PRESSED, not isDisabled and popUp.isVisible and popUp.isDownThreeTricks, [&] {
                drawToolbarButton(
                    index,
                    HandshakeIcon,
                    GameText::DownThree,
                    UiSound::Open,
                    [&] {
                        ctx().talonDiscardPopUp.isVisible = true;
                        ctx().talonDiscardPopUp.isDownThreeTricks = true;
                    },
                    IsBottom,
                    IsRight);
            });
        });
        if (const auto* odds = isDisabled or popUp.isVisible ? nullptr : activeDecisionOdds()) {
            if (const auto* opt = findDecisionOddsOption(*odds, PREF_PASS); opt and opt->best) {
                smooth::strokeRoundedRectangle(toolbarButtonRect(index, IsBottom, IsRight), 0.28f, 3.f, greenColor());
            }
        }
        return;
    }
    auto& button = ctx().offerButton;
    const auto reason = std::invoke([&] {
        if (ruleRestriction != GameText::None) { return ruleRestriction; }
        if (ctx().gamePause.id != 0) { return GameText::GamePaused; }
        if (not button.isPossible
            or ctx().offerPopUp.isVisible
            or gameActionReleaseBlocked()
            or ctx().gameInput.cardPlay
            or ctx().cardsOnTable.contains(ctx().turnPlayerId)) {
            return GameText::ToolbarOfferWait;
        }
        return GameText::None;
    });
    withGuiState(STATE_DISABLED, reason != GameText::None, [&] {
        withGuiState(STATE_PRESSED, reason == GameText::None and button.isVisible, [&] {
            drawToolbarButton(index, HandshakeIcon, GameText::ToolbarMakeOffer, menuSound(button.isVisible), [&] {
                button.isVisible = not button.isVisible;
            });
        });
    });
    if (reason != GameText::None
        and sceneOwnsMouse()
        and r::Mouse::GetPosition().CheckCollision(toolbarButtonRect(index, true, true))) {
        ctx().tooltip
            = fmt::format("{}\n{}", ctx().localizeText(GameText::ToolbarMakeOffer), ctx().localizeText(reason));
    }
}

// LOG OUT in the lobby, ABANDON GAME during a game, or return to the lobby from the end screen
auto drawLogoutButton() -> void
{
    if (not ctx().isLoggedIn) { return; }
    const auto mode = currentLogoutMode();
    if (mode == LogoutMode::AbandonGame and ctx().isGameOver) {
        withGuiState(STATE_DISABLED, isPractice() and not lobbyActionAvailable(), [&] {
            drawToolbarButton(1, AbandonGameIcon, GameText::ToolbarReturnToLobby, UiSound::Close, returnToLobby, false);
        });
        return;
    }
    const auto isAsking = ctx().logoutMessage.isVisible and ctx().logoutMessage.mode == mode;
    const auto isLeavingPractice = isPractice() and mode == LogoutMode::AbandonGame;
    withGuiState(STATE_DISABLED, isLeavingPractice and not lobbyActionAvailable(), [&] {
        withGuiState(STATE_PRESSED, isAsking, [&] {
            drawToolbarButton(
                1,
                mode == LogoutMode::AbandonGame ? AbandonGameIcon : LogoutIcon,
                isLeavingPractice                     ? GameText::ToolbarLeavePractice
                    : mode == LogoutMode::AbandonGame ? GameText::ToolbarAbandonGame
                                                      : GameText::ToolbarLogOut,
                UiSound::Open,
                [&] {
                    ctx().logoutMessage.isVisible = true;
                    ctx().logoutMessage.mode = mode;
                    ctx().logoutMessage.windowBoxPos
                        = dialogPos(roundedWindowUi::MessageBoxW, roundedWindowUi::MessageBoxH);
                },
                false);
        });
    });
}

auto drawStatButton() -> void
{
    const auto tooltip = ctx().isGameStarted and isDecisionOddsActive()
        ? fmt::format(
              "{}\n{}", ctx().localizeText(GameText::ToolbarStatistics), ctx().localizeText(GameText::GameNotRecorded))
        : ctx().localizeText(GameText::ToolbarStatistics);
    drawToolbarButton(
        4,
        StatIcon,
        tooltip,
        UiSound::Open,
        [&] {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
            EM_ASM(
                {
                    const url = new URL(UTF8ToString($2) || "http://" + window.location.hostname + ":8081/");
                    url.searchParams.set("selectedUserId", UTF8ToString($0));
                    if ($1) { url.searchParams.set("selectLatestGame", "1"); }
                    window.open(url.href, "_blank", "noopener");
                },
                ctx().myPlayerId.c_str(),
                ctx().isGameStarted and not isPractice() ? 1 : 0,
                PREFBUFF_URL);
#pragma GCC diagnostic pop
        },
        false,
        true);
}

// clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
#pragma GCC diagnostic ignored "-Winvalid-pp-token"
[[nodiscard]] auto voiceMicVolume() -> int
{ return EM_ASM_INT({ return Module.prefAudio?.getMicVolume() ?? 100; }); }

[[nodiscard]] auto voicePeerVolume(const std::string& playerId) -> int
{ return EM_ASM_INT({ return Module.prefAudio?.getPeerVolume(UTF8ToString($0)) ?? 100; }, playerId.c_str()); }

[[nodiscard]] auto voicePeerConnected(const std::string& playerId) -> bool
{ return EM_ASM_INT({ return Module.prefAudio?.isPeerConnected(UTF8ToString($0)) ? 1 : 0; }, playerId.c_str()) != 0; }

auto setVoiceMicVolume(const int volume) -> void
{ EM_ASM({ Module.prefAudio?.setMicVolume($0); }, volume); }

auto setVoicePeerVolume(const std::string& playerId, const int volume) -> void
{ EM_ASM({ Module.prefAudio?.setPeerVolume(UTF8ToString($0), $1); }, playerId.c_str(), volume); }
#pragma GCC diagnostic pop
// clang-format on

auto toggleVoice() -> void
{
    ctx().voice.isMuted = not ctx().voice.isMuted;
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM({
        Module.prefAudio?.setVoiceMuted($0 !== 0);
    }, ctx().voice.isMuted);
#pragma GCC diagnostic pop
    // clang-format on
    saveToLocalStorage(VoiceMutedStorageKey, ctx().voice.isMuted ? "true" : "false");
}

auto drawVoiceButton() -> void
{
    const auto muted = ctx().voice.isMuted;
    drawToolbarButton(
        1,
        muted ? VoiceOffIcon : VoiceOnIcon,
        muted ? GameText::ToolbarUnmuteVoice : GameText::ToolbarMuteVoice,
        switchSound(muted),
        [&] { toggleVoice(); },
        false,
        false);
}

auto drawMicButton() -> void
{
    withGuiState(STATE_DISABLED, ctx().microphone.isError, [&] {
        const auto muted = ctx().microphone.isMuted;
        drawToolbarButton(
            2,
            muted ? MicOffIcon : MicOnIcon,
            muted ? GameText::ToolbarUnmuteMic : GameText::ToolbarMuteMic,
            switchSound(muted),
            [&] { toggleMic(); },
            false,
            false);
    });
}

auto drawVoiceVolumeButton() -> void
{
    auto& menu = ctx().voiceVolumeMenu;
    withGuiState(STATE_PRESSED, menu.isVisible, [&] {
        drawToolbarButton(
            VoiceToolbarButtons,
            VoiceVolumeIcon,
            GameText::VoiceVolume,
            menuSound(menu.isVisible),
            [&] {
                if (menu.isVisible) {
                    menu.hide();
                } else {
                    menu.isVisible = true;
                }
            },
            false,
            false);
    });
}

namespace roundedWindowUi {

constexpr auto BadgeSize = 44.f;
constexpr auto CloseSize = 42.f;
constexpr auto TitleOffset = Pad + BadgeSize + 16.f;
constexpr auto TitleEndGap = 12.f;
constexpr auto TitleScale = 0.75f;
constexpr auto TitleSpacing = 2.f;

// Width of a window with the badge, the unscaled title and the close button.
[[nodiscard]] auto titleWidth(const std::string& title) -> float
{
    const auto textW = ctx().fontM.MeasureText(title, ctx().fontSizeM() * TitleScale, TitleSpacing).x;
    return TitleOffset + textW + TitleEndGap + CloseSize + Pad;
}

[[nodiscard]] auto controlPaint(const int control, const GuiState state) -> ControlPaint
{
    const auto offset = static_cast<int>(state) * 3;
    return {
        getGuiColor(control, BASE + offset),
        getGuiColor(control, BORDER + offset),
        getGuiColor(control, TEXT + offset)};
}

[[nodiscard]] auto currentPalette() -> Palette
{
    // Match the old window and group boxes; only the small headings may need a stronger theme color.
    const Color background = getGuiColor(BACKGROUND_COLOR);
    const Color line = getGuiColor(LINE_COLOR);
    const auto title = controlPaint(STATUSBAR, STATE_NORMAL);
    const auto level = luminance(background);
    const Color selectionText = getGuiColor(LISTVIEW, TEXT_COLOR_PRESSED);
    const auto candidates = std::array{line, title.border, title.text, selectionText};
    for (const auto color : candidates) {
        if (contrast(luminance(color), level) >= 4.5f) { return {background, line, color, title}; }
    }
    return {background, line, contrast(1.f, level) > contrast(0.f, level) ? WHITE : BLACK, title};
}

auto surface(
    const r::Rectangle& box,
    const float leftRadius,
    const float rightRadius,
    const Color fill,
    const Color border,
    const float borderWidth) -> void
{
    smooth::fillConvexPolygon(smooth::roundedRectanglePoints(box, leftRadius, rightRadius), fill);
    strokeInsetRoundedRectangle(box, leftRadius, rightRadius, borderWidth, border);
}

auto surface(const r::Rectangle& box, const float radius, const Color fill, const Color border, const float borderWidth)
    -> void
{ surface(box, radius, radius, fill, border, borderWidth); }

// Paint the vertical, arrowless bars used by the client over the unchanged raygui input geometry.
auto paintVerticalScrollBar(const r::Rectangle& bounds, const float requestedThumb, const float fraction) -> void
{
    const auto border = getStyle(SCROLLBAR, BORDER_WIDTH);
    const auto inset = border + getStyle(SCROLLBAR, SCROLL_PADDING);
    const auto thumbInset = border + getStyle(SCROLLBAR, SCROLL_SLIDER_PADDING);
    const auto track
        = r::Rectangle{bounds.x + inset, bounds.y + border, bounds.width - inset * 2.f, bounds.height - border * 2.f};
    if (track.height <= 2.f or track.width <= 0.f or bounds.width <= thumbInset * 2.f) { return; }
    const auto thumbH = std::clamp(std::floor(requestedThumb), 1.f, track.height - 2.f);
    const auto thumbY = track.y + std::floor((track.height - thumbH) * std::clamp(fraction, 0.f, 1.f));
    auto state = static_cast<GuiState>(GuiGetState());
    if (state != STATE_DISABLED and not GuiIsLocked()) {
        if (guiControlExclusiveMode) {
            // A captured bar keeps its pressed paint even while the mouse is off the thumb.
            const auto& capture = guiControlExclusiveRec;
            const auto matches = std::abs(bounds.x - capture.x) < 0.01f
                and std::abs(bounds.y - capture.y) < 0.01f
                and std::abs(bounds.width - capture.width) < 0.01f
                and std::abs(bounds.height - capture.height) < 0.01f;
            if (matches and IsMouseButtonDown(MOUSE_LEFT_BUTTON)) { state = STATE_PRESSED; }
        } else if (CheckCollisionPointRec(guiMousePosition(), bounds)) {
            state = STATE_FOCUSED;
        }
    }
    drawScrollRail(track, {bounds.x + thumbInset, thumbY, bounds.width - thumbInset * 2.f, thumbH}, state);
}

auto drawScrollPanel(const r::Rectangle& bounds, const r::Rectangle& content, r::Vector2& scroll, r::Rectangle& view)
    -> void
{
    const auto border = getStyle(DEFAULT, BORDER_WIDTH);
    const auto barW = getStyle(LISTVIEW, SCROLLBAR_WIDTH);
    constexpr auto rayguiMinPanelH = 2.f * RAYGUI_WINDOWBOX_STATUSBAR_HEIGHT;
    const auto height = std::max(bounds.height, rayguiMinPanelH);
    const auto innerH = height - 2.f * border;
    const auto hasBar = content.height > innerH;
    // Keep raygui's own rendering for any future horizontal or arrowed bar; both current panels are vertical.
    if (content.width > bounds.width - 2.f * border - (hasBar ? barW : 0.f)
        or GuiGetStyle(SCROLLBAR, ARROWS_VISIBLE) != 0) {
        GuiScrollPanel(bounds, nullptr, content, &scroll, &view);
        return;
    }
    const auto frame = r::Rectangle{bounds.x, bounds.y, bounds.width, height};
    auto state = static_cast<GuiState>(GuiGetState());
    // Unlike buttons, the native scroll panel reflects hover even while its scrollbar owns the mouse.
    if (state != STATE_DISABLED and not GuiIsLocked() and CheckCollisionPointRec(guiMousePosition(), frame)) {
        state = IsMouseButtonDown(MOUSE_LEFT_BUTTON) ? STATE_PRESSED : STATE_FOCUSED;
    }
    withoutGuiPaint([&] { GuiScrollPanel(bounds, nullptr, content, &scroll, &view); });
    surface(
        frame,
        12.f,
        getGuiColor(BACKGROUND_COLOR),
        controlPaint(LISTVIEW, state).border,
        getStyle(LISTVIEW, BORDER_WIDTH));
    if (not hasBar) { return; }
    const auto barX = GuiGetStyle(LISTVIEW, SCROLLBAR_SIDE) == SCROLLBAR_LEFT_SIDE
        ? bounds.x + border
        : bounds.x + bounds.width - barW - border;
    const auto bar = r::Rectangle{barX, bounds.y + border, barW, std::max(innerH, 40.f)};
    const auto thumb = innerH / std::floor(content.height) * (std::floor(height) - 2.f * border);
    const auto maxScroll = std::max(1.f, std::floor(content.height - height + border));
    paintVerticalScrollBar(bar, thumb, -scroll.y / maxScroll);
}

auto drawList(const r::Rectangle& box, const std::string& text, int& first, int& active) -> void
{
    // Raygui splits an empty string into one item, which can leave an invisible scrollbar under the mouse.
    if (std::empty(text)) {
        first = 0;
        active = -1;
        return;
    }
    const auto rowH = getStyle(LISTVIEW, LIST_ITEMS_HEIGHT);
    const auto gap = getStyle(LISTVIEW, LIST_ITEMS_SPACING);
    const auto step = rowH + gap;
    if (GuiGetStyle(SCROLLBAR, ARROWS_VISIBLE) != 0 or step <= 0.f) {
        GuiListView(box, text.c_str(), &first, &active);
        return;
    }
    auto count = 0;
    const auto rows = GuiTextSplit(text.c_str(), ';', &count, nullptr);
    const auto boxBorder = getStyle(LISTVIEW, BORDER_WIDTH);
    const auto border = getStyle(DEFAULT, BORDER_WIDTH);
    const auto scrolls = step * static_cast<float>(count) > box.height;
    const auto barW = scrolls ? getStyle(LISTVIEW, SCROLLBAR_WIDTH) : 0.f;
    const auto visible = std::min(count, static_cast<int>(std::floor(box.height) / step));
    auto focus = -1;
    withoutGuiPaint([&] { GuiListViewEx(box, nullptr, count, &first, &active, &focus); });
    const auto state = static_cast<GuiState>(GuiGetState());
    const auto disabled = state == STATE_DISABLED;
    const auto frameState = not disabled
            and not GuiIsLocked()
            and not guiControlExclusiveMode
            and CheckCollisionPointRec(guiMousePosition(), box)
        ? STATE_FOCUSED
        : state;
    surface(box, 9.f, getGuiColor(BACKGROUND_COLOR), controlPaint(LISTVIEW, frameState).border, boxBorder);
    auto row = r::Rectangle{box.x + gap, box.y + gap + border, box.width - gap * 2.f - border - barW, rowH};
    for (auto i = first; i < first + visible; ++i) {
        const auto paint = controlPaint(
            LISTVIEW,
            disabled          ? STATE_DISABLED
                : i == active ? STATE_PRESSED
                : i == focus  ? STATE_FOCUSED
                              : STATE_NORMAL);
        const auto w = getStyle(LISTVIEW, LIST_ITEMS_BORDER_WIDTH);
        if (i == active or (not disabled and i == focus)) {
            surface(row, 7.f, paint.fill, paint.border, w);
        } else if (GuiGetStyle(LISTVIEW, LIST_ITEMS_BORDER_NORMAL) != 0) {
            strokeInsetRoundedRectangle(row, 7.f, w, getGuiColor(LISTVIEW, BORDER_COLOR_NORMAL));
        }
        GuiDrawText(rows[i], GetTextBounds(DEFAULT, row), GuiGetStyle(LISTVIEW, TEXT_ALIGNMENT), paint.text);
        row.y += step;
    }
    if (scrolls and count > visible) {
        const auto bar
            = r::Rectangle{box.x + box.width - boxBorder - barW, box.y + boxBorder, barW, box.height - 2.f * border};
        const auto thumb = box.height * static_cast<float>(visible) / static_cast<float>(count);
        paintVerticalScrollBar(bar, thumb, static_cast<float>(first) / static_cast<float>(count - visible));
    }
}

auto panelSurface(const r::Rectangle& box, const Palette& palette) -> void
{ surface(box, 15.f, palette.background, palette.line); }

[[nodiscard]] auto drawPanel(const r::Rectangle& box, const GameText heading, const Palette& palette) -> r::Rectangle
{
    panelSurface(box, palette);
    label(
        {box.x + Pad, box.y, box.width - 2.f * Pad, PanelHeadingH},
        ctx().localizeText(heading),
        palette.heading,
        false,
        ctx().fontS,
        0.88f);
    return {box.x + PanelPad, box.y + PanelHeadingH, box.width - 2.f * PanelPad, box.height - PanelHeadingH - PanelPad};
}

[[nodiscard]] auto hovered(const WindowId id, const r::Rectangle& box) -> bool
{
    return ownsMouse(id)
        and not GuiIsLocked()
        and not guiControlExclusiveMode
        and GuiGetState() != STATE_DISABLED
        and r::Mouse::GetPosition().CheckCollision(box);
}

// As on a raygui toggle, a current interaction takes precedence over an idle selection.
[[nodiscard]] auto pointerState(const bool isHovered, const bool isSelected = false) -> GuiState
{
    if (not isHovered) { return isSelected ? STATE_PRESSED : STATE_NORMAL; }
    return r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON) ? STATE_PRESSED : STATE_FOCUSED;
}

[[nodiscard]] auto drawSwitchBody(
    const bool isHovered,
    const r::Rectangle& row,
    const GameText text,
    bool& isOn,
    const bool isEnabled,
    const GameText onNote = GameText::None) -> bool
{
    const auto clicked = isHovered and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON);
    if (clicked) { toggleControl(isOn); }
    constexpr auto w = 52.f;
    constexpr auto h = 28.f;
    const auto middleY = row.y + row.height * 0.5f;
    const auto track = r::Rectangle{row.x + row.width - 8.f - w, middleY - h * 0.5f, w, h};
    const auto toggle = controlPaint(TOGGLE, isEnabled ? pointerState(isHovered, isOn) : STATE_DISABLED);
    surface(track, h * 0.5f, toggle.fill, toggle.border);
    smooth::fillCircle({track.x + (isOn ? w - h * 0.5f : h * 0.5f), middleY}, 8.f, toggle.text);
    const auto mainText = ctx().localizeText(text);
    const auto mainW = ctx().fontS.MeasureText(mainText, fontSize(ctx().fontS), FontSpacing).x;
    const auto fullLabelW = std::max(0.f, track.x - 12.f - (row.x + 8.f));
    const auto reservedMainW = std::min(mainW, fullLabelW);
    auto labelW = fullLabelW;
    if (isOn and onNote != GameText::None) {
        static constexpr auto noteGap = 12.f;
        static constexpr auto noteScale = 0.8f;
        const auto maxNoteW = std::max(0.f, fullLabelW - reservedMainW - noteGap);
        if (maxNoteW > 0.f) {
            const auto noteText = ctx().localizeText(onNote);
            const auto noteW = ctx().fontS.MeasureText(noteText, fontSize(ctx().fontS) * noteScale, FontSpacing).x;
            const auto noteBoxW = std::min(noteW, maxNoteW);
            const auto noteX = track.x - noteGap - noteBoxW;
            const auto noteColor = isEnabled ? mutedTextColor(LABEL, currentPalette().background)
                                             : controlPaint(LABEL, STATE_DISABLED).text;
            label({noteX, row.y, noteBoxW, row.height}, noteText, noteColor, false, ctx().fontS, noteScale);
            labelW = std::max(0.f, noteX - noteGap - (row.x + 8.f));
        }
    }
    label(
        {row.x + 8.f, row.y, labelW, row.height},
        mainText,
        controlPaint(LABEL, isEnabled ? pointerState(isHovered) : STATE_DISABLED).text);
    return clicked;
}

// A switch of `isOn` in the window `id`, the label at the left of the row; with `isEnabled` false it is shown disabled
// and can't be switched. Returns whether it was switched.
[[nodiscard]] auto drawSwitch(
    const WindowId id, const r::Rectangle& row, const GameText text, bool& isOn, const bool isEnabled) -> bool
{ return drawSwitchBody(isEnabled and hovered(id, row), row, text, isOn, isEnabled); }

[[nodiscard]] auto drawSceneSwitch(
    const r::Rectangle& row, const GameText text, bool& isOn, const GameText onNote, const bool isEnabled) -> bool
{
    const auto isHovered = isEnabled
        and sceneOwnsMouse()
        and not GuiIsLocked()
        and not guiControlExclusiveMode
        and GuiGetState() != STATE_DISABLED
        and r::Mouse::GetPosition().CheckCollision(row);
    return drawSwitchBody(
        isHovered, {row.x + 12.f, row.y, row.width - 24.f, row.height}, text, isOn, isEnabled, onNote);
}

[[nodiscard]] auto closeRect(const r::Vector2& pos, const float width) -> r::Rectangle
{ return {pos.x + width - Pad - CloseSize, pos.y + (HeaderH - CloseSize) * 0.5f, CloseSize, CloseSize}; }

[[nodiscard]] auto backRect(const r::Vector2& pos) -> r::Rectangle
{ return {pos.x + Pad, pos.y + (HeaderH - BadgeSize) * 0.5f, BadgeSize, BadgeSize}; }

// the title bar without its buttons: the close button, and the back button where there is one (`drawBackButton`), so
// that a press on them doesn't move the window, which takes no click then
[[nodiscard]] auto titleDragRect(const r::Vector2& pos, const float width, const bool hasBack = false) -> r::Rectangle
{
    const auto left = hasBack ? backRect(pos).x + BadgeSize : pos.x;
    return {left, pos.y, closeRect(pos, width).x - left, HeaderH};
}

auto paintChrome(const r::Rectangle& box, const Palette& palette) -> void
{
    surface({box.x - 6.f, box.y + 6.f, box.width + 12.f, box.height + 12.f}, 26.f, {0, 0, 0, 36});
    surface({box.x - 2.f, box.y + 5.f, box.width + 4.f, box.height + 6.f}, 23.f, {0, 0, 0, 55});
    constexpr auto radius = 22.f;
    surface(box, radius, palette.background);
    surface({box.x, box.y, box.width, HeaderH}, radius, palette.title.fill);
    r::Rectangle{box.x, box.y + HeaderH - radius, box.width, radius}.Draw(palette.title.fill);
    strokeInsetRoundedRectangle(box, radius, 1.5f, palette.line);
    const auto headerLine = r::Rectangle{box.x + Pad, box.y + HeaderH - 1.f, box.width - Pad * 2.f, 2.f};
    headerLine.Draw(palette.title.border);
}

auto paintCloseMark(const r::Rectangle& box, const float halfSize, const float thickness, const Color color) -> void
{
    const auto x = box.x + box.width * 0.5f;
    const auto y = box.y + box.height * 0.5f;
    smooth::line({x - halfSize, y - halfSize}, {x + halfSize, y + halfSize}, thickness, color);
    smooth::line({x + halfSize, y - halfSize}, {x - halfSize, y + halfSize}, thickness, color);
}

auto drawChrome(
    const WindowId id,
    const r::Rectangle& box,
    const std::string& title,
    const char* icon,
    const CloseButton buttonMode,
    const Palette* colors) -> bool
{
    const auto close = closeRect({box.x, box.y}, box.width);
    const auto isHovered = buttonMode == CloseButton::Enabled and hovered(id, close);
    if (withClickSound(isHovered and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON), UiSound::Close)) { return true; }

    const auto palette = colors ? *colors : currentPalette();
    paintChrome(box, palette);
    const auto badge = r::Rectangle{box.x + Pad, box.y + (HeaderH - BadgeSize) * 0.5f, BadgeSize, BadgeSize};
    surface(badge, 12.f, palette.background, palette.title.border);
    if (icon) {
        label(badge, icon, palette.heading, true, ctx().fontAwesome, 0.5f);
    } else {
        label(badge, std::string{DiamondSign}, palette.heading, true);
    }
    const auto titleX = box.x + TitleOffset;
    const auto titleEnd = buttonMode == CloseButton::Hidden ? box.x + box.width - Pad : close.x - TitleEndGap;
    label(
        {titleX, box.y, titleEnd - titleX, HeaderH},
        title,
        palette.title.text,
        false,
        ctx().fontM,
        TitleScale,
        TitleSpacing);
    if (buttonMode == CloseButton::Hidden) { return false; }
    const auto button
        = controlPaint(BUTTON, buttonMode == CloseButton::Disabled ? STATE_DISABLED : pointerState(isHovered));
    surface(close, 11.f, button.fill, button.border);
    paintCloseMark(close, 6.f, 2.5f, button.text);
    return false;
}

auto drawBackButton(const WindowId id, const r::Rectangle& box, const bool isEnabled) -> bool
{
    const auto back = backRect({box.x, box.y});
    const auto isHovered = isEnabled and hovered(id, back);
    const auto button = controlPaint(BUTTON, isEnabled ? pointerState(isHovered) : STATE_DISABLED);
    surface(back, 12.f, button.fill, button.border);
    const auto x = back.x + back.width * 0.5f - 2.f;
    const auto y = back.y + back.height * 0.5f;
    smooth::line({x + 4.f, y - 7.f}, {x - 3.f, y}, 2.5f, button.text);
    smooth::line({x - 3.f, y}, {x + 4.f, y + 7.f}, 2.5f, button.text);
    if (isHovered) { ctx().tooltip = ctx().localizeText(GameText::ToolbarSettings); }
    return withClickSound(isHovered and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON), UiSound::Close);
}

} // namespace roundedWindowUi

[[nodiscard]] auto isVoiceVolumeShown() -> bool
{ return ctx().isLoggedIn and voiceAvailable() and ctx().voiceVolumeMenu.isVisible; }

auto drawVoiceVolumeRow(const r::Rectangle& row, const PlayerId& playerId, const std::string& label) -> void
{
    using namespace roundedWindowUi;
    static constexpr auto thumbRadius = 11.f;
    static constexpr auto trackH = 7.f;
    auto& menu = ctx().voiceVolumeMenu;
    const auto& font = ctx().fontS;
    const auto fontSize = ctx().fontSizeS();
    const auto track = r::Rectangle{row.x, row.y + fontSize, row.width, row.height - fontSize};
    const auto left = track.x + thumbRadius;
    const auto width = track.width - 2.f * thumbRadius;
    const auto mouse = r::Mouse::GetPosition();
    const auto ownsPointer = ownsMouse(WindowId::VoiceVolume);
    const auto isMic = playerId == ctx().myPlayerId;
    const auto muted = isMic ? ctx().microphone.isMuted : ctx().voice.isMuted;
    const auto hovered = not muted and ownsPointer and mouse.CheckCollision(track);
    // Show the effective level without overwriting the setting restored on unmute.
    auto value = muted ? 0 : isMic ? voiceMicVolume() : voicePeerVolume(playerId);
    if (hovered and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) {
        menu.draggedPlayer = playerId;
        menu.volumeAtPress = value;
    }
    const auto& windows = ctx().windows;
    // A drag stays on its player even if a peer above it disconnects or the pointer leaves the window.
    const auto dragging = not muted
        and menu.draggedPlayer == playerId
        and windows.isLeftGestureActive
        and windows.leftPressOwner == WindowId::VoiceVolume;
    if (dragging) {
        const auto nextValue = static_cast<int>(std::lround(std::clamp((mouse.x - left) / width, 0.f, 1.f) * 100.f));
        if (nextValue != value) {
            value = nextValue;
            if (isMic) {
                setVoiceMicVolume(value);
            } else {
                setVoicePeerVolume(playerId, value);
            }
        }
        if (value != menu.volumeAtPress and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON)) {
            playSound(UiSound::Select);
        }
    }

    const auto measure = [&](const std::string& text) { return font.MeasureText(text, fontSize, FontSpacing).x; };
    const auto labelW = row.width - measure("100%") - 16.f;
    auto shownLabel = label;
    for (auto end = std::size(label); end > 0 and measure(shownLabel) > labelW;) {
        end = previousCharacter(label, end);
        shownLabel = label.substr(0, end) + Ellipsis;
    }
    if (shownLabel != label and ownsPointer and mouse.CheckCollision(r::Rectangle{row.x, row.y, labelW, fontSize})) {
        ctx().tooltip = label;
    }
    const auto state = muted                 ? STATE_DISABLED
        : dragging                           ? STATE_PRESSED
        : hovered and not menu.draggedPlayer ? STATE_FOCUSED
                                             : STATE_NORMAL;
    const auto valueText = fmt::format("{}%", value);
    const Color textColor = muted ? mutedTextColor(LABEL) : getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    font.DrawText(shownLabel, {row.x, row.y}, fontSize, FontSpacing, textColor);
    font.DrawText(valueText, {row.x + row.width - measure(valueText), row.y}, fontSize, FontSpacing, textColor);

    const auto y = track.y + track.height * 0.5f;
    const auto knobX = left + width * static_cast<float>(value) * 0.01f;
    const auto slider = controlPaint(SLIDER, state);
    const auto rail = getGuiColor(SLIDER, muted ? BASE_COLOR_DISABLED : BASE_COLOR_NORMAL);
    const auto isInteracting = state == STATE_FOCUSED or state == STATE_PRESSED;
    auto fill = state == STATE_NORMAL ? slider.border : slider.text;
    if (isInteracting) {
        const auto railLevel = luminance(rail);
        const auto panelLevel = luminance(getGuiColor(BACKGROUND_COLOR));
        const auto normal = controlPaint(SLIDER, STATE_NORMAL);
        fill = textColor;
        for (const auto color : {slider.border, slider.text, normal.border, normal.text}) {
            const auto level = luminance(color);
            if (contrast(level, railLevel) >= 3.f and contrast(level, panelLevel) >= 3.f) {
                fill = color;
                break;
            }
        }
    }
    surface({left, y - trackH * 0.5f, width, trackH}, trackH * 0.5f, rail, slider.border);
    if (value > 0) { smooth::fillRoundedRectangle({left, y - trackH * 0.5f, knobX - left, trackH}, 1.f, fill); }
    smooth::fillCircle({knobX, y}, thumbRadius, fill);
    if (isInteracting) { smooth::ring({knobX, y}, thumbRadius + 2.f, thumbRadius + 4.f, fill); }
}

auto drawVoiceVolumeMenu() -> void
{
    using namespace roundedWindowUi;
    auto& menu = ctx().voiceVolumeMenu;
    if (not isVoiceVolumeShown()) {
        menu.hide();
        return;
    }

    auto peers = std::array<const Player*, MaxPlayers - 1>{};
    auto peerCount = 0uz;
    for (const auto& [playerId, player] : ctx().players) {
        if (playerId != ctx().myPlayerId and player.subscription and voicePeerConnected(playerId)) {
            peers[peerCount++] = &player;
            if (peerCount == std::size(peers)) { break; }
        }
    }
    static constexpr auto rowH = layout::SliderRowH;
    const auto rowsH = rowH * static_cast<float>(1 + peerCount);
    menu.box = r::Rectangle{
        menu.windowBoxPos.x, menu.windowBoxPos.y, menu.windowBoxW, HeaderH + (Pad + PanelPad) * 2.f + rowsH};
    const auto palette = currentPalette();
    if (drawChrome(
            WindowId::VoiceVolume,
            menu.box,
            GameText::VoiceVolumeTitle,
            VoiceVolumeIcon,
            menu.draggedPlayer ? CloseButton::Disabled : CloseButton::Enabled,
            &palette)) {
        menu.hide();
        return;
    }

    static constexpr auto inset = Pad + PanelPad;
    auto row = r::Rectangle{menu.box.x + inset, menu.box.y + HeaderH + inset, menu.box.width - 2.f * inset, rowH};
    panelSurface(r::Rectangle{row.x, row.y, row.width, rowsH} + PanelPad, palette);
    drawVoiceVolumeRow(row, ctx().myPlayerId, ctx().localizeText(GameText::MyMicrophone));
    for (const auto* peer : std::span{peers}.first(peerCount)) {
        row.y += rowH;
        r::Rectangle{row.x, row.y - 5.f, row.width, 1.f}.Draw(palette.line);
        drawVoiceVolumeRow(row, peer->id, peer->name);
    }
    if (not r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON)) { menu.draggedPlayer.reset(); }
}

auto LadderMenu::placeWindowBox(const float width, const float height) -> r::Rectangle
{
    if (moving) { hasBeenGrabbed = true; }
    if (not hasBeenGrabbed) {
        // in the right column, in line with the last button of the toolbar (LEAVE, LOG OUT)
        windowBoxPos = layout::rightColumn(width);
    }
    windowBoxW = width;
    windowBox = r::Rectangle{windowBoxPos.x, windowBoxPos.y, width, height};
    return windowBox;
}

auto drawLadderButton() -> void
{
    withGuiState(STATE_PRESSED, ctx().ladderMenu.isVisible, [&] {
        drawToolbarButton(
            LadderMenu::ToolbarIndex,
            LadderIcon,
            GameText::ToolbarLadder,
            menuSound(ctx().ladderMenu.isVisible),
            [&] {
                ctx().ladderMenu.isVisible = not ctx().ladderMenu.isVisible;
                if (ctx().ladderMenu.isVisible) { sendLadderStandingsRequest(); }
            },
            false);
    });
}

// The upper-right status space ends at the first toolbar button and stays to the right of the table panels.
[[nodiscard]] auto tableBadgeGutter() -> r::Rectangle
{
    const auto sheet = scoreSheetRect();
    const auto left = sheet.x + sheet.width + layout::Gap;
    const auto button = toolbarButtonRect(4, false, true);
    return {left, button.y, button.x - ToolbarButtonGap - left, button.height};
}

auto drawTableStatusBadge(
    const std::string& text,
    const r::Rectangle& gutter,
    const bool showBotMark,
    const Player* dealer = nullptr,
    const std::string& subtitle = {}) -> void
{
    static constexpr auto padX = layout::PanelPad + layout::IconGap;
    static constexpr auto avatarInset = 10.f;
    const auto height = gutter.height;
    const auto botRadius = height * 0.36f;
    const auto botWidth = botRadius * 1.5f;
    const auto botSpace = botWidth + layout::IconGap;
    static constexpr auto CircledDigitHeightRatio = 1532.f / 2384.f;
    static constexpr auto CircledDigitCenterOffset = (746.f - 709.f) / 1532.f;
    const auto avatarSide = height - avatarInset * 2.f;
    const auto trick = dealer ? animatedTrickCounter(*dealer) : AnimatedTrickCounter{};
    const auto hasTrick = not trick.text.empty();
    const auto trickFontSize = static_cast<int>(std::round(avatarSide / CircledDigitHeightRatio));
    const auto trickTextSize
        = hasTrick ? ctx().fontL.MeasureText(trick.text, static_cast<float>(trickFontSize), FontSpacing) : r::Vector2{};
    const auto trickSlotW = hasTrick ? avatarSide : 0.f;
    const auto leadingPad = dealer ? avatarInset : padX;
    const auto trailingPad = hasTrick ? avatarInset : padX;
    const auto available = gutter.width - leadingPad - trailingPad;
    if (available <= 0.f or text.empty()) { return; }

    const auto& font = ctx().fontS;
    const auto size = ctx().fontSizeS();
    const auto reconnecting = dealer and dealer->disconnected and dealer->id != ctx().myPlayerId;
    const auto status = reconnecting ? fmt::format("— {}", connectionBadgeText(*dealer)) : std::string{};
    const auto joined = reconnecting ? fmt::format("{} {}", text, status) : std::string{};
    const auto& label = reconnecting ? joined : text;
    const auto extent = font.MeasureText(label, size, FontSpacing);
    const auto hasSubtitle = not reconnecting and not subtitle.empty();
    const auto subSize = size * 0.85f;
    const auto subtitleExtent = hasSubtitle ? font.MeasureText(subtitle, subSize, FontSpacing) : r::Vector2{};
    const auto contentExtent = std::max(extent.x, subtitleExtent.x);
    const auto botFits = showBotMark and contentExtent + botSpace <= available;
    const auto markInset = dealer ? avatarSide + layout::Gap : botFits ? botSpace : 0.f;
    const auto trickSpace = hasTrick ? trickSlotW + layout::Gap : 0.f;
    const auto textRoom = available - markInset - trickSpace;
    if (textRoom <= 0.f or contentExtent <= 0.f) { return; }

    // Keep the countdown together and readable when the toolbar leaves a narrower gutter.
    const auto stacked = hasSubtitle or (reconnecting and extent.x > textRoom);
    const auto titleSize = reconnecting and stacked ? font.MeasureText(text, size, FontSpacing) : extent;
    const auto& secondLine = hasSubtitle ? subtitle : status;
    const auto secondFontSize = hasSubtitle ? subSize : size;
    const auto secondSize = hasSubtitle ? subtitleExtent
        : stacked                       ? font.MeasureText(status, size, FontSpacing)
                                        : r::Vector2{};
    const auto naturalWidth = std::max(titleSize.x, secondSize.x);
    const auto scale = std::min(1.f, textRoom / naturalWidth);
    const auto width = std::min(gutter.width, naturalWidth * scale + markInset + trickSpace + leadingPad + trailingPad);
    const auto box = r::Rectangle{gutter.x + gutter.width - width, gutter.y, width, height};
    const auto fill = getGuiColor(TEXTBOX, BASE_COLOR_NORMAL);
    const auto [badgeFill, border, ink] = reconnecting
        ? connectionBadgePaint()
        : roundedWindowUi::ControlPaint{
              .fill = fill,
              .border = contrastingInk(getGuiColor(BUTTON, BORDER_COLOR_NORMAL), fill, 3.f),
              .text = contrastingInk(getGuiColor(TEXTBOX, TEXT_COLOR_NORMAL), fill),
          };
    const auto centerY = box.y + height * 0.5f;
    const auto contentX = box.x + leadingPad;
    // This gutter is over the canvas. Preblend the held fill so the polygon's triangle joins don't double-blend it.
    const auto surfaceFill = reconnecting and ctx().gamePause.reconnectHeldAt.has_value()
        ? ColorAlphaBlend(getGuiColor(BACKGROUND_COLOR), badgeFill, WHITE)
        : badgeFill;
    roundedWindowUi::surface(box, height * 0.5f, RoundedButtonRadius, surfaceFill, border);
    if (dealer) {
        drawPlayerAvatar(*dealer, {contentX, box.y + avatarInset, avatarSide, avatarSide});
    } else if (markInset > 0.f) {
        drawBotMark({contentX + botWidth * 0.5f, centerY}, botRadius, ink, badgeFill);
    }
    const auto lineStep = (titleSize.y + layout::LineGap * 0.5f) * scale;
    const auto textTop = centerY - (stacked ? lineStep + secondSize.y * scale : titleSize.y * scale) * 0.5f;
    const auto textX = contentX + markInset;
    font.DrawText(stacked ? text : label, {textX, textTop}, size * scale, FontSpacing * scale, ink);
    if (stacked) {
        const auto secondInk = hasSubtitle ? fieldHintColor(ink, surfaceFill) : ink;
        font.DrawText(secondLine, {textX, textTop + lineStep}, secondFontSize * scale, FontSpacing * scale, secondInk);
    }
    if (hasTrick) {
        const auto trickCenter = r::Vector2{
            box.x + box.width - avatarInset - trickSlotW * 0.5f, centerY + avatarSide * CircledDigitCenterOffset};
        const auto trickBounds = centeredGuiLabelBounds(trickCenter, trickTextSize);
        withGuiFont(ctx().fontL, [&] {
            withGuiStyle(DEFAULT, TEXT_SIZE, trickFontSize, [&] {
                withGuiStyle(LABEL, TEXT_COLOR_NORMAL, ColorToInt(ink), [&] {
                    withGuiStyle(LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER, [&] {
                        drawGuiLabelAnimatedScale(trick.text, trickBounds, trick.scaleX, trick.scaleY);
                    });
                });
            });
        });
    }
}

// The dealer has no hand on the table, so their avatar and status go together beside the toolbar.
auto drawDealerBadge() -> void
{
    if (ctx().isGameOver) { return; }
    const auto dealer = dealerId();
    if (not dealer) { return; }

    const auto& player = ctx().player(*dealer);
    const auto isOwn = *dealer == ctx().myPlayerId;
    const auto reconnecting = player.disconnected and not isOwn;
    // The sheet already names the dealer. Keep the sitting-out instruction and the reconnect warning.
    if (ctx().scoreSheet.isVisible and not isOwn and not reconnecting) { return; }
    const auto text = isOwn ? ctx().localizeText(GameText::YouAreDealer)
        : reconnecting      ? fmt::format("{} ({})", player.name, ctx().localizeText(GameText::Dealer))
                            : fmt::format("{} — {}", player.name, ctx().localizeText(GameText::Dealer));
    drawTableStatusBadge(text, tableBadgeGutter(), false, &player);
}

// Keep the game mode visible even when the score sheet is open or the clocks are hidden.
auto drawPracticeBadge() -> void
{
    const auto notRecorded = isDecisionOddsActive();
    drawTableStatusBadge(
        ctx().localizeText(GameText::PracticeLabel),
        tableBadgeGutter(),
        true,
        nullptr,
        notRecorded ? ctx().localizeText(GameText::PracticeNotRecorded) : std::string{});
}

auto speechBubbleCooldown() -> void
{
    waitFor(1s, [] {
        --ctx().phrasesMenu.cooldown;
        if (ctx().phrasesMenu.cooldown <= 0) {
            ctx().phrasesMenu.cooldown = PhrasesMenu::SendCooldownInSec;
            ctx().phrasesMenu.isSendButtonActive = true;
            return;
        }
        speechBubbleCooldown();
    });
}

[[nodiscard]] constexpr auto caseFoldCodePoint(const char32_t cp) -> char32_t
{
    if (cp >= U'A' and cp <= U'Z') { return cp - U'A' + U'a'; }
    if (cp >= U'\u0410' and cp <= U'\u042F') { return cp - U'\u0410' + U'\u0430'; } // А-Я -> а-я
    if (cp == U'\u0401') { return U'\u0451'; } // Ё -> ё
    if (cp == U'\u0404') { return U'\u0454'; } // Є -> є
    if (cp == U'\u0406') { return U'\u0456'; } // І -> і
    if (cp == U'\u0407') { return U'\u0457'; } // Ї -> ї
    if (cp == U'\u0490') { return U'\u0491'; } // Ґ -> ґ
    return cp;
}

[[nodiscard]] auto toCaseFoldedCodePoints(const std::string_view text) -> std::vector<char32_t>
{
    auto out = std::vector<char32_t>{};
    out.reserve(std::size(text));
    const auto* bytes = reinterpret_cast<const unsigned char*>(std::data(text));
    auto i = 0uz;
    while (i < std::size(text)) {
        char32_t cp = bytes[i];
        auto advance = 1uz;
        if ((bytes[i] & 0xE0) == 0xC0 and i + 1 < std::size(text) and (bytes[i + 1] & 0xC0) == 0x80) {
            cp = (static_cast<char32_t>(bytes[i] & 0x1F) << 6) | static_cast<char32_t>(bytes[i + 1] & 0x3F);
            advance = 2;
        } else if (
            (bytes[i] & 0xF0) == 0xE0
            and i + 2 < std::size(text)
            and (bytes[i + 1] & 0xC0) == 0x80
            and (bytes[i + 2] & 0xC0) == 0x80) {
            cp = (static_cast<char32_t>(bytes[i] & 0x0F) << 12)
                | (static_cast<char32_t>(bytes[i + 1] & 0x3F) << 6)
                | static_cast<char32_t>(bytes[i + 2] & 0x3F);
            advance = 3;
        } else if (
            (bytes[i] & 0xF8) == 0xF0
            and i + 3 < std::size(text)
            and (bytes[i + 1] & 0xC0) == 0x80
            and (bytes[i + 2] & 0xC0) == 0x80
            and (bytes[i + 3] & 0xC0) == 0x80) {
            cp = (static_cast<char32_t>(bytes[i] & 0x07) << 18)
                | (static_cast<char32_t>(bytes[i + 1] & 0x3F) << 12)
                | (static_cast<char32_t>(bytes[i + 2] & 0x3F) << 6)
                | static_cast<char32_t>(bytes[i + 3] & 0x3F);
            advance = 4;
        }
        out.push_back(caseFoldCodePoint(cp));
        i += advance;
    }
    return out;
}

[[nodiscard]] auto isFuzzyMatch(const std::string_view str, const std::span<const char32_t> patternCodePoints) -> bool
{
    if (std::empty(patternCodePoints)) { return true; }
    const auto strCodePoints = toCaseFoldedCodePoints(str);
    auto i = 0uz;
    for (char32_t cp : strCodePoints) {
        if (cp == patternCodePoints[i] and (++i == std::size(patternCodePoints))) { return true; }
    }
    return false;
}

[[nodiscard]] auto fuzzySearch(const std::span<const std::string> strings, const std::string_view pattern)
    -> std::vector<std::string>
{
    const auto patternCodePoints = toCaseFoldedCodePoints(pattern);
    return strings
        | rv::filter([&patternCodePoints](const std::string_view str) { return isFuzzyMatch(str, patternCodePoints); })
        | rng::to_vector;
}

auto drawPhrasesMenu() -> void
{
    using namespace roundedWindowUi;
    auto& menu = ctx().phrasesMenu;
    if (not menu.isVisible) { return; }
    static constexpr auto inputH = layout::ControlH;
    static constexpr auto inset = Pad + PanelPad;
    const auto inputPos = r::Vector2{menu.windowBoxPos.x + inset, menu.windowBoxPos.y + HeaderH + inset};
    const auto phrasesListView = r::Vector2{inputPos.x, inputPos.y + inputH + Gap};
    static auto input = TextField{};
    static auto scrollIndex = 0;
    static auto activeIndex = -1;
    // Filter on this frame's edits. A selection in the old list no longer names the same phrase.
    const auto hasKeys = hasKeyboard(WindowId::Phrases);
    const auto edit = hasKeys ? editTextField(input, false, textCharacters(PhrasesMenu::MaxMessageLength)) : TextEdit{};
    if (edit.isChanged) {
        activeIndex = -1;
        scrollIndex = 0;
    }
    const auto& origPhrases = menuPhrases(ctx().lang, ctx().hasSubscription);
    const auto phrases = fuzzySearch(origPhrases, input.text);
    const auto joinedPhrases = phrases | rv::intersperse(";") | rv::join | ToString;
    const auto phrasesToShow = std::min(PhrasesMenu::VisiblePhrases, static_cast<float>(std::size(phrases)));
    const auto phrasesListViewH = phrases_layout::listH(phrasesToShow, getStyle(DEFAULT, BORDER_WIDTH));
    // SEND under the panel, as wide as the window's content, as PROFILE in the settings
    const auto sendButton = r::Rectangle{
        menu.windowBoxPos.x + Pad,
        phrasesListView.y + phrasesListViewH + PanelPad + Gap,
        PhrasesMenu::windowBoxW - Pad * 2.f,
        layout::ControlH};
    const auto height = phrases_layout::windowBoxH(phrasesListViewH);
    menu.windowBox = r::Rectangle{menu.windowBoxPos.x, menu.windowBoxPos.y, PhrasesMenu::windowBoxW, height};
    const auto palette = currentPalette();
    if (drawChrome(WindowId::Phrases, menu.windowBox, GameText::Phrases, PhrasesIcon, CloseButton::Enabled, &palette)) {
        menu.isVisible = false;
        return;
    }

    // Frame the editor and list together.
    const auto panelH = phrasesListView.y + phrasesListViewH - inputPos.y;
    panelSurface(r::Rectangle{inputPos.x, inputPos.y, PhrasesMenu::ListViewW, panelH} + PanelPad, palette);
    drawInputField(
        {inputPos.x, inputPos.y, PhrasesMenu::ListViewW, inputH},
        input,
        false,
        hasKeys,
        GameText::PhrasesFieldHint,
        {.window = WindowId::Phrases,
         .kind = TextFieldKind::Text,
         .enterKey = EnterKeyKind::Send,
         .maxLength = PhrasesMenu::MaxMessageLength});
    withGuiFont(ctx().fontS, [&] {
        withGuiStyle(LISTVIEW, TEXT_ALIGNMENT, TEXT_ALIGN_LEFT, [&] {
            const auto previous = activeIndex;
            drawList(
                {phrasesListView.x, phrasesListView.y, PhrasesMenu::ListViewW, phrasesListViewH},
                joinedPhrases,
                scrollIndex,
                activeIndex);
            if (activeIndex != previous and not joinedPhrases.empty()) { playSound(UiSound::Select); }
        });
        // what SEND sends: the selected phrase, or else what is typed, as a message of the player's own
        const auto hasPhrase = activeIndex >= 0 and activeIndex < std::ssize(phrases);
        const auto sendLabel = std::invoke([&] {
            if (hasPhrase) { return GameText::SendPhrase; }
            if (not std::empty(input.text)) { return GameText::SendMessage; }
            return GameText::Send;
        });
        const auto sendText
            = menu.isSendButtonActive ? ctx().localizeText(sendLabel) : fmt::format("{}", menu.cooldown);
        const auto clicked = withGuiState(STATE_DISABLED, not menu.isSendButtonActive, [&] {
            return drawRoundedButtonInput(sendButton, sendText.c_str());
        });
        if (not menu.isSendButtonActive or (not clicked and edit.formKey != KeyInput::Kind::Enter)) { return; }
        auto text = hasPhrase ? phrases[static_cast<std::size_t>(activeIndex)] : input.text;
        if (std::empty(text) or not sendSpeechBubble(text)) { return; }
        playSound(UiSound::Send);
        menu.text.insert_or_assign(ctx().myPlayerId, std::move(text));
        input.wipe();
        activeIndex = -1;
        scrollIndex = 0;
        menu.isSendButtonActive = false;
        speechBubbleCooldown();
    });
}

namespace settingsUi {

using namespace roundedWindowUi;

[[nodiscard]] auto hovered(const r::Rectangle& box) -> bool
{ return roundedWindowUi::hovered(WindowId::Settings, box); }

// Like the previous lists, language and deck choices take effect on the press. With `drawBelow`, the name is at the top
// of a choice (`layout::ControlH`) and `drawBelow` draws in the rest of it.
[[nodiscard]] auto drawChoices(
    const r::Rectangle& box,
    const std::span<const GameText> choices,
    int selected,
    const std::function<void(int, const r::Rectangle&)>& drawBelow = {},
    const bool enabled = true) -> int
{
    constexpr auto gap = 6.f;
    const auto count = static_cast<int>(choices.size());
    const auto cellW = (box.width - gap * static_cast<float>(count - 1)) / static_cast<float>(count);
    const auto cellAt = [&](const int i) {
        return r::Rectangle{box.x + static_cast<float>(i) * (cellW + gap), box.y, cellW, box.height};
    };
    if (enabled and r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON)) {
        for (auto i = 0; i < count; ++i) {
            if (hovered(cellAt(i))) {
                selected = i;
                break;
            }
        }
    }
    for (auto i = 0; i < count; ++i) {
        const auto cell = cellAt(i);
        const auto isHovered = enabled and hovered(cell);
        const auto isSelected = i == selected;
        const auto paint = controlPaint(BUTTON, enabled ? pointerState(isHovered, isSelected) : STATE_DISABLED);
        surface(cell, 10.f, paint.fill, paint.border);
        const auto labelH = drawBelow ? layout::ControlH : cell.height;
        label(
            {cell.x + 8.f, cell.y, cell.width - 16.f, labelH},
            ctx().localizeText(choices[static_cast<std::size_t>(i)]),
            paint.text,
            true);
        if (drawBelow) { drawBelow(i, {cell.x, cell.y + labelH, cell.width, cell.height - labelH}); }
        if (isSelected) {
            r::Rectangle{cell.x + cell.width * 0.5f - 8.f, cell.y + cell.height - 5.f, 16.f, 2.f}.Draw(paint.text);
        }
    }
    return selected;
}

// The cards that show a deck in its choice: a picture card and an ace, of the size of those of the last trick
constexpr auto DeckSampleCards = std::array<CardNameView, 2>{"king_of_spades", "ace_of_diamonds"};
constexpr auto DeckSampleGap = 8.f;
constexpr auto DeckSampleH = LastTrickOrTalonCardH + 14.f; // below the name, down to the mark of the selected choice

// The sample cards of the deck (once its package is there: they are fetched as the settings open), in the middle of
// `box`, in the language of the cards; faded when the choice is disabled
auto drawDeckSample(const std::string_view deck, const r::Rectangle& box, const bool enabled) -> void
{
    const auto tint = enabled ? WHITE : Fade(WHITE, 0.4f);
    if (not cardPackReady(deck == "atlas")) { return; }
    const auto scale = std::min(cardScale() * SmallCard::DrawnScale, 1.f); // as the small cards are made
    const auto count = static_cast<float>(DeckSampleCards.size());
    const auto width = count * LastTrickOrTalonCardW + (count - 1.f) * DeckSampleGap;
    auto x = box.x + (box.width - width) * 0.5f;
    for (const auto name : DeckSampleCards) {
        const auto& texture
            = scaledTexture(handCardResourcePath(name, deck, isEnglishCardLanguage()), {CardWidth, CardHeight}, scale);
        drawScaledTexture(texture, {x, box.y, LastTrickOrTalonCardW, LastTrickOrTalonCardH}, tint);
        x += LastTrickOrTalonCardW + DeckSampleGap;
    }
}

// Swatches use the colors of each table scheme, not the skin of the settings.
constexpr auto Schemes = std::array{
    std::pair{GameText::Dracula, Color{189, 147, 249, 255}},
    std::pair{GameText::Genesis, Color{172, 60, 60, 255}},
    std::pair{GameText::Amber, Color{243, 147, 51, 255}},
    std::pair{GameText::Dark, Color{135, 135, 135, 255}},
    std::pair{GameText::Cyber, Color{81, 191, 211, 255}},
    std::pair{GameText::Jungle, Color{151, 175, 129, 255}},
    std::pair{GameText::Lavanda, Color{150, 110, 192, 255}},
    std::pair{GameText::Bluish, Color{180, 232, 243, 255}}};
constexpr auto SchemeRows = 3;
constexpr auto SchemeRowH = static_cast<int>(layout::ListRowH);
constexpr auto SchemeGap = static_cast<int>(layout::ListRowGap);
constexpr auto SchemeStep = SchemeRowH + SchemeGap;
constexpr auto SchemeListH = static_cast<float>(SchemeRows * SchemeStep + 2 * SchemeGap);

[[nodiscard]] auto drawSchemeList(const r::Rectangle& box, int& first, const int active, const Palette& palette) -> int
{
    constexpr auto count = static_cast<int>(Schemes.size());
    if (first < 0) { first = std::clamp(active - SchemeRows + 1, 0, count - SchemeRows); }
    auto selected = active;
    // Keep raygui's list and scrollbar input. Paint over the same geometry with our own rows, swatches and thumb.
    withGuiStyles(LISTVIEW, {{BORDER_WIDTH, 0}, {LIST_ITEMS_HEIGHT, SchemeRowH}, {LIST_ITEMS_SPACING, SchemeGap}}, [&] {
        const auto previousAlpha = guiAlpha;
        const auto _ = gsl::finally([previousAlpha] { GuiSetAlpha(previousAlpha); });
        GuiSetAlpha(0.f);
        GuiListViewEx(box, nullptr, count, &first, &selected, nullptr);
    });
    if (selected < 0) { selected = active; } // the running scheme can't be deselected
    surface(box, 11.f, palette.background);
    const auto borderW = getStyle(DEFAULT, BORDER_WIDTH);
    const auto scrollW = getStyle(LISTVIEW, SCROLLBAR_WIDTH);
    for (auto i = 0; i < SchemeRows; ++i) {
        const auto row = r::Rectangle{
            box.x + SchemeGap,
            box.y + SchemeGap + borderW + static_cast<float>(i * SchemeStep),
            box.width - 2.f * SchemeGap - borderW - scrollW,
            SchemeRowH};
        const auto index = first + i;
        const auto isSelected = index == selected;
        const auto isHovered = hovered(row);
        const auto paint = controlPaint(LISTVIEW, pointerState(isHovered, isSelected));
        if (isSelected or isHovered) { surface(row, 8.f, paint.fill, paint.border); }
        const auto& [text, swatch] = Schemes[static_cast<std::size_t>(index)];
        const auto midY = row.y + row.height * 0.5f;
        smooth::fillCircle({row.x + 17.f, midY}, 6.f, swatch);
        label({row.x + 33.f, row.y, row.width - 66.f, row.height}, ctx().localizeText(text), paint.text);
        if (isSelected) {
            const auto x = row.x + row.width - 19.f;
            smooth::line({x - 7.f, midY}, {x - 2.f, midY + 5.f}, 2.5f, paint.text);
            smooth::line({x - 2.f, midY + 5.f}, {x + 7.f, midY - 5.f}, 2.5f, paint.text);
        }
    }
    // the bar as in the other lists (`drawList`)
    const auto bar = r::Rectangle{box.x + box.width - scrollW, box.y, scrollW, box.height - 2.f * borderW};
    const auto thumbH = box.height * static_cast<float>(SchemeRows) / static_cast<float>(count);
    paintVerticalScrollBar(bar, thumbH, static_cast<float>(first) / static_cast<float>(count - SchemeRows));
    return selected;
}

[[nodiscard]] auto drawSwitch(const r::Rectangle& row, const GameText text, bool& isOn, const bool isEnabled = true)
    -> bool
{ return roundedWindowUi::drawSwitch(WindowId::Settings, row, text, isOn, isEnabled); }

[[nodiscard]] auto drawProfileButton(const r::Rectangle& box, const bool enabled) -> bool
{
    const auto isHovered = enabled and hovered(box);
    const auto button = controlPaint(BUTTON, enabled ? pointerState(isHovered) : STATE_DISABLED);
    surface(box, 12.f, button.fill, button.border);
    label(
        {box.x + 18.f, box.y, box.width - 54.f, box.height}, ctx().localizeText(GameText::ProfileButton), button.text);
    const auto x = box.x + box.width - 22.f;
    const auto y = box.y + box.height * 0.5f;
    smooth::line({x - 4.f, y - 6.f}, {x + 2.f, y}, 2.5f, button.text);
    smooth::line({x + 2.f, y}, {x - 4.f, y + 6.f}, 2.5f, button.text);
    return withClickSound(isHovered and r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON), UiSound::Open);
}

} // namespace settingsUi

auto drawSettingsMenu() -> void
{
    using namespace settingsUi;
    auto& menu = ctx().settingsMenu;
    if (not menu.isVisible) { return; }

    const auto palette = currentPalette();
    constexpr auto choiceH = layout::ControlH;
    constexpr auto switchH = layout::CompactH;
    constexpr auto profileH = layout::ControlH;
    constexpr auto contentW = SettingsMenu::windowBoxW - Pad * 2.f;
    const auto pos = menu.windowBoxPos;
    auto y = pos.y + HeaderH + Gap;
    const auto nextPanel = [&](const float contentH) {
        const auto h = PanelHeadingH + contentH + PanelPad;
        const auto bounds = r::Rectangle{pos.x + Pad, y, contentW, h};
        y += h + Gap;
        return bounds;
    };
    const auto lang = nextPanel(choiceH);
    const auto scheme = nextPanel(SchemeListH);
    const auto deck = nextPanel(choiceH + DeckSampleH);
    const auto isLoggedIn = ctx().isLoggedIn;
    const auto showVoiceChat = isLoggedIn and ctx().hasSubscription;
    const auto communication = showVoiceChat ? std::optional{nextPanel(switchH)} : std::nullopt;
    constexpr auto otherRows = 3;
    const auto other = nextPanel(switchH * static_cast<float>(otherRows) + 2.f * static_cast<float>(otherRows - 1));
    const auto profile = r::Rectangle{pos.x + Pad, y, contentW, profileH};
    menu.windowBox = r::Rectangle{pos.x, pos.y, SettingsMenu::windowBoxW, profile.y + profile.height + Pad - pos.y};
    if (drawChrome(
            WindowId::Settings, menu.windowBox, GameText::Settings, SettingsIcon, CloseButton::Enabled, &palette)) {
        menu.isVisible = false;
        return;
    }

    constexpr auto langs = std::array{GameText::English, GameText::Ukrainian, GameText::Russian};
    constexpr auto decks = std::array{GameText::Atlas, GameText::Poker};
    const auto langChoice = drawChoices(drawPanel(lang, GameText::Language, palette), langs, menu.langIdSelect);
    const auto schemeChoice = drawSchemeList(
        drawPanel(scheme, GameText::ColorScheme, palette), menu.colorSchemeIdScroll, menu.colorSchemeIdSelect, palette);
    // the deck and the time of day are of the game: disabled until a player logs in, as PROFILE is
    const auto deckChoice = drawChoices(
        drawPanel(deck, GameText::Deck, palette),
        decks,
        menu.deckIdSelect,
        [&](const int i, const auto& box) { drawDeckSample(i == 0 ? "atlas" : "poker", box, isLoggedIn); },
        isLoggedIn);
    if (communication) {
        const auto comm = drawPanel(*communication, GameText::Communication, palette);
        const auto voiceRow = r::Rectangle{comm.x, comm.y, comm.width, switchH};
        if (drawSwitch(voiceRow, GameText::VoiceChat, menu.voiceChat)) {
            if (menu.voiceChat) {
                if (voiceAvailable()) { initAudioEngine(); }
            } else {
                teardownAudioEngine();
            }
            const auto key = fmt::format("{}{}", LocalStoragePrefix, VoiceChatStorageKey);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
            const auto saved = EM_ASM_INT(
                {
                    try {
                        localStorage.setItem(UTF8ToString($0), $1 ? 'true' : 'false');
                        return 1;
                    } catch (error) {
                        console.warn('Cannot save voice setting', error);
                        return 0;
                    }
                },
                key.c_str(),
                menu.voiceChat);
            if (not saved) {
                const auto warning = ctx().localizeText(GameText::SettingNotSaved);
                EM_ASM({ window.alert(UTF8ToString($0)); }, warning.c_str());
            }
#pragma GCC diagnostic pop
        }
    }
    const auto toggles = drawPanel(other, GameText::Other, palette);
    const auto fpsRow = r::Rectangle{toggles.x, toggles.y, toggles.width, switchH};
    const auto timeRow = r::Rectangle{toggles.x, toggles.y + switchH + 2.f, toggles.width, switchH};
    const auto soundRow = r::Rectangle{toggles.x, toggles.y + (switchH + 2.f) * 2.f, toggles.width, switchH};
    r::Rectangle{toggles.x + 8.f, toggles.y + switchH, toggles.width - 16.f, 2.f}.Draw(palette.line);
    r::Rectangle{toggles.x + 8.f, toggles.y + switchH * 2.f + 2.f, toggles.width - 16.f, 2.f}.Draw(palette.line);
    // the ping is named only once a player is logged in
    if (drawSwitch(fpsRow, isLoggedIn ? GameText::ShowPingAndFps : GameText::ShowFps, menu.showPingAndFps)) {
        if (menu.showPingAndFps) {
            saveToLocalStorage("show_ping_and_fps", "true");
        } else {
            removeFromLocalStorage("show_ping_and_fps");
        }
    }
    if (drawSwitch(timeRow, GameText::ShowTimeOfDay, menu.showTimeOfDay, isLoggedIn)) {
        if (menu.showTimeOfDay) {
            removeFromLocalStorage("show_time_of_day");
        } else {
            saveToLocalStorage("show_time_of_day", "false");
        }
    }
    if (drawSwitch(soundRow, GameText::SoundEffects, menu.soundEffects)) {
        if (menu.soundEffects) {
            removeFromLocalStorage("sound_effects");
        } else {
            saveToLocalStorage("sound_effects", "false");
            ctx().sound.withoutSoundEffects();
        }
    }

    const auto showProfile = drawProfileButton(profile, ctx().isLoggedIn);
    // Apply choices once the window has been drawn, so all its labels use the same language for the frame.
    if (langChoice != menu.langIdSelect) {
        playSound(UiSound::Select);
        loadLang(localizeText(langs[static_cast<std::size_t>(langChoice)], GameLang::English));
        updateScoreboardTable();
    }
    if (schemeChoice != menu.colorSchemeIdSelect) {
        playSound(UiSound::Select);
        loadColorScheme(localizeText(Schemes[static_cast<std::size_t>(schemeChoice)].first, GameLang::English));
        setDefaultFont();
    }
    if (deckChoice != menu.deckIdSelect) {
        playSound(UiSound::Select);
        loadDeck(localizeText(decks[static_cast<std::size_t>(deckChoice)], GameLang::English));
    }

    // During a game too: only the name isn't changed then.
    if (showProfile) {
        menu.isVisible = false;
        if (ctx().profileWindow.isVisible) {
            raiseWindow(WindowId::Profile);
        } else {
            ctx().profileWindow.show(ctx().myPlayerName);
            std::ignore = sendLadderVisibilityRequest();
        }
    }
}

struct TextLine {
    std::size_t start{};
    std::size_t length{};
    r::Vector2 position;
};

enum class TextFlow {
    TopToBottom,
    BottomToTop,
};

enum class ShapeRotation {
    Deg0,
    Deg90,
    Deg270,
};

[[nodiscard]] auto edgeXAtY(const r::Vector2 start, const r::Vector2 end, const float y) -> float
{ return start.x + (y - start.y) * (end.x - start.x) / (end.y - start.y); }

[[nodiscard]] auto isSpace(const char ch) -> bool
{ return ch == ' '; }

[[nodiscard]] auto isWrapPoint(const char ch) -> bool
{ return ch == ' ' or ch == '.'; }

[[nodiscard]] auto advanceForRotation(const float width, const float rotationDegrees) -> r::Vector2
{
    if (rotationDegrees == 90.f) { return {0.f, width}; }
    if (rotationDegrees == 270.f) { return {0.f, -width}; }
    return {width, 0.f};
}

[[nodiscard]] auto rotationDegrees(const ShapeRotation rotation) -> float
{
    switch (rotation) {
    case ShapeRotation::Deg0: return 0.f;
    case ShapeRotation::Deg90: return 90.f;
    case ShapeRotation::Deg270: return 270.f;
    }
    return 0.f;
}

[[nodiscard]] auto rotatePoint(
    const r::Vector2 point, const r::Vector2 center, const ShapeRotation rotation, const bool inverse = false)
    -> r::Vector2
{
    const auto dx = point.x - center.x;
    const auto dy = point.y - center.y;
    switch (rotation) {
    case ShapeRotation::Deg0: return point;
    case ShapeRotation::Deg90:
        return inverse ? r::Vector2{center.x + dy, center.y - dx} : r::Vector2{center.x - dy, center.y + dx};
    case ShapeRotation::Deg270:
        return inverse ? r::Vector2{center.x - dy, center.y + dx} : r::Vector2{center.x + dy, center.y - dx};
    }
    return point;
}

[[nodiscard]] auto orderTrapezoidCorners(const std::array<r::Vector2, 4>& points) -> std::array<r::Vector2, 4>
{
    auto sorted = points;
    rng::sort(sorted, [](const auto& lhs, const auto& rhs) {
        if (lhs.y < rhs.y) { return true; }
        if (rhs.y < lhs.y) { return false; }
        return lhs.x < rhs.x;
    });
    auto top = std::array{sorted[0], sorted[1]};
    auto bottom = std::array{sorted[2], sorted[3]};
    rng::sort(top, {}, &r::Vector2::x);
    rng::sort(bottom, {}, &r::Vector2::x);
    return {bottom[0], bottom[1], top[1], top[0]};
}

[[maybe_unused]] auto drawTextInTrapezoid(
    const r::Font& font,
    const std::string& text,
    const std::string& suffix,
    const r::Vector2 bottomLeft,
    const r::Vector2 bottomRight,
    const r::Vector2 topRight,
    const r::Vector2 topLeft,
    const float fontSize,
    const float spacing,
    const float padding,
    const TextFlow flow,
    const ShapeRotation rotation,
    const r::Color colorText,
    const r::Color colorSuffix) -> void
{
    const auto combinedText = text + suffix;
    const auto suffixStart = text.size();
    const auto center = r::Vector2{
        (bottomLeft.x + bottomRight.x + topRight.x + topLeft.x) * 0.25f,
        (bottomLeft.y + bottomRight.y + topRight.y + topLeft.y) * 0.25f,
    };
    const auto layoutCorners = orderTrapezoidCorners({
        rotatePoint(bottomLeft, center, rotation, true),
        rotatePoint(bottomRight, center, rotation, true),
        rotatePoint(topRight, center, rotation, true),
        rotatePoint(topLeft, center, rotation, true),
    });
    const auto layoutBottomLeft = layoutCorners[0];
    const auto layoutBottomRight = layoutCorners[1];
    const auto layoutTopRight = layoutCorners[2];
    const auto layoutTopLeft = layoutCorners[3];
    const auto lineHeight = fontSize + 2.0f;
    const auto leadingPadding = padding + fontSize * 0.15f;
    const auto minY = layoutTopLeft.y + padding;
    const auto maxY = layoutBottomLeft.y - padding - fontSize;
    const auto trimLeadingIgnored = [](std::string_view value) {
        while (not value.empty() and isWrapPoint(value.front())) { value.remove_prefix(1); }
        return value;
    };
    const auto nextTrimmedPrefix = [&](std::string_view value) {
        value = trimLeadingIgnored(value);
        const auto breakIt = rng::find_if(value, isWrapPoint);
        if (breakIt == value.end()) { return std::string_view{}; }
        value.remove_prefix(static_cast<std::size_t>(breakIt - value.begin()) + 1);
        return trimLeadingIgnored(value);
    };
    const auto layoutLines = [&](const std::string_view value, const float startY) {
        auto lines = std::vector<TextLine>{};
        auto y = startY;
        auto textIndex = std::size_t{0};
        const auto baseOffset = static_cast<std::size_t>(value.data() - combinedText.data());
        while (textIndex < value.size() and y <= maxY) {
            const auto lineCenterY = y + fontSize * 0.5f;
            const auto lineLeft = edgeXAtY(layoutBottomLeft, layoutTopLeft, lineCenterY) + leadingPadding;
            const auto lineRight = edgeXAtY(layoutBottomRight, layoutTopRight, lineCenterY) - padding;
            const auto availableWidth = lineRight - lineLeft;
            if (availableWidth <= 0.0f) { break; }
            const auto firstNonSpace = rng::find_if_not(value | rv::drop(textIndex), isSpace);
            textIndex = static_cast<std::size_t>(firstNonSpace - value.begin());
            if (textIndex >= value.size()) { break; }
            auto lineEnd = textIndex;
            auto lastBreak = std::string::npos;
            while (lineEnd < value.size()) {
                const auto candidate = std::string{value.substr(textIndex, lineEnd - textIndex + 1)};
                if (MeasureTextEx(font, candidate.c_str(), fontSize, spacing).x > availableWidth) { break; }

                if (isWrapPoint(value[lineEnd])) { lastBreak = lineEnd; }
                ++lineEnd;
            }
            if (lineEnd == textIndex) { break; }
            if (lineEnd < value.size() and lastBreak != std::string::npos and lastBreak >= textIndex) {
                lineEnd = lastBreak;
            } else {
                --lineEnd;
            }
            auto lineLength = lineEnd - textIndex + 1;
            while (lineLength > 0 and isSpace(value[textIndex + lineLength - 1])) { --lineLength; }
            lines.push_back({baseOffset + textIndex, lineLength, {lineLeft, y}});
            textIndex = lineEnd + 1;
            y += lineHeight;
        }
        return std::pair{lines, textIndex >= value.size()};
    };
    const auto layoutLinesBottomToTop = [&](const std::string_view value) {
        auto lines = std::vector<TextLine>{};
        auto y = maxY;
        auto textIndex = std::size_t{0};
        const auto baseOffset = static_cast<std::size_t>(value.data() - combinedText.data());
        while (textIndex < value.size() and y >= minY) {
            const auto lineCenterY = y + fontSize * 0.5f;
            const auto lineLeft = edgeXAtY(layoutBottomLeft, layoutTopLeft, lineCenterY) + leadingPadding;
            const auto lineRight = edgeXAtY(layoutBottomRight, layoutTopRight, lineCenterY) - padding;
            const auto availableWidth = lineRight - lineLeft;
            if (availableWidth <= 0.0f) { break; }
            const auto firstNonSpace = rng::find_if_not(value | rv::drop(textIndex), isSpace);
            textIndex = static_cast<std::size_t>(firstNonSpace - value.begin());
            if (textIndex >= value.size()) { break; }
            auto lineEnd = textIndex;
            auto lastBreak = std::string::npos;
            while (lineEnd < value.size()) {
                const auto candidate = std::string{value.substr(textIndex, lineEnd - textIndex + 1)};
                if (MeasureTextEx(font, candidate.c_str(), fontSize, spacing).x > availableWidth) { break; }

                if (isWrapPoint(value[lineEnd])) { lastBreak = lineEnd; }
                ++lineEnd;
            }
            if (lineEnd == textIndex) { break; }
            if (lineEnd < value.size() and lastBreak != std::string::npos and lastBreak >= textIndex) {
                lineEnd = lastBreak;
            } else {
                --lineEnd;
            }
            auto lineLength = lineEnd - textIndex + 1;
            while (lineLength > 0 and isSpace(value[textIndex + lineLength - 1])) { --lineLength; }
            lines.push_back({baseOffset + textIndex, lineLength, {lineLeft, y}});
            textIndex = lineEnd + 1;
            y -= lineHeight;
        }
        return std::pair{lines, textIndex >= value.size()};
    };

    auto visibleText = trimLeadingIgnored(std::string_view{combinedText});
    auto lines = std::vector<TextLine>{};
    for (;;) {
        const auto [candidateLines, fits]
            = flow == TextFlow::BottomToTop ? layoutLinesBottomToTop(visibleText) : layoutLines(visibleText, minY);
        lines = candidateLines;
        if (fits or visibleText.empty()) { break; }
        visibleText = nextTrimmedPrefix(visibleText);
    }

    const auto angle = rotationDegrees(rotation);
    for (const auto& line : lines) {
        const auto lineText = std::string_view{combinedText}.substr(line.start, line.length);
        const auto drawPosition = rotatePoint(line.position, center, rotation);
        const auto textLength = std::min(line.length, suffixStart > line.start ? suffixStart - line.start : 0uz);
        const auto textPart = lineText.substr(0, textLength);
        const auto suffixPart = lineText.substr(textLength);

        if (not textPart.empty()) {
            font.DrawText(std::string{textPart}, drawPosition, {0.0f, 0.0f}, angle, fontSize, spacing, colorText);
        }
        if (not suffixPart.empty()) {
            auto suffixPosition = drawPosition;
            if (not textPart.empty()) {
                const auto textWidth = font.MeasureText(std::string{textPart}, fontSize, spacing).x;
                suffixPosition += advanceForRotation(textWidth, angle);
            }
            font.DrawText(std::string{suffixPart}, suffixPosition, {0.0f, 0.0f}, angle, fontSize, spacing, colorSuffix);
        }
    }
}

auto drawFourPlayerScoreSheet() -> void
{
    const auto seats = getTableSeats();
    if (not seats.top) { return; }
    const auto& leftId = seats.left;
    const auto& topId = *seats.top;
    const auto& rightId = seats.right;
    const auto& bottomId = seats.bottom;

    const auto thick = getGuiButtonBorderWidth();
    const auto borderColor = getGuiColor(BORDER_COLOR_NORMAL);
    const auto sheetColor = getGuiColor(BASE_COLOR_NORMAL);
    const auto c = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    static const auto fSize = ctx().fontSizeS();
    static const auto gap = fSize / 4.f;
    static const auto& font = ctx().fontS;
    static constexpr auto Padding = 10.0f;
    static constexpr auto fSpace = FontSpacing;
    static constexpr auto rotateL = 90.f;
    static constexpr auto rotateR = 270.f;
    const auto rl = scoreSheetRect();
    const auto sheetS = rl.width;
    const auto center = r::Vector2{rl.x + sheetS * 0.5f, rl.y + sheetS * 0.5f};
    const auto radius = sheetS / 20.f;
    static constexpr auto posm = 0.19f;
    static constexpr auto poss = 0.27f;
    static constexpr auto frameRadius = 22.f;

    const auto rm = r::Rectangle{
        rl.x + sheetS * posm, rl.y + sheetS * posm, sheetS * (1.f - 2.f * posm), sheetS * (1.f - 2.f * posm)};
    const auto rs = r::Rectangle{
        rl.x + sheetS * poss, rl.y + sheetS * poss, sheetS * (1.f - 2.f * poss), sheetS * (1.f - 2.f * poss)};

    const auto cornerInset = std::max(thick, frameRadius * 0.34f);
    const auto tlCorner = r::Vector2{rl.x + cornerInset, rl.y + cornerInset};
    const auto trCorner = r::Vector2{rl.x + rl.width - cornerInset, rl.y + cornerInset};
    const auto blCorner = r::Vector2{rl.x + cornerInset, rl.y + rl.height - cornerInset};
    const auto brCorner = r::Vector2{rl.x + rl.width - cornerInset, rl.y + rl.height - cornerInset};

    const auto tl0 = r::Vector2{rl.x, rl.y};
    const auto tr0 = r::Vector2{rl.x + rl.width, rl.y};
    const auto bl0 = r::Vector2{rl.x, rl.y + rl.height};
    const auto br0 = r::Vector2{rl.x + rl.width, rl.y + rl.height};

    const auto tl1 = r::Vector2{rm.x, rm.y};
    const auto tr1 = r::Vector2{rm.x + rm.width, rm.y};
    const auto bl1 = r::Vector2{rm.x, rm.y + rm.height};
    const auto br1 = r::Vector2{rm.x + rm.width, rm.y + rm.height};

    const auto tl2 = r::Vector2{rs.x, rs.y};
    const auto tr2 = r::Vector2{rs.x + rs.width, rs.y};
    const auto bl2 = r::Vector2{rs.x, rs.y + rs.height};
    const auto br2 = r::Vector2{rs.x + rs.width, rs.y + rs.height};

    const auto x1 = rm.x + rm.width / 3.f;
    const auto x2 = rm.x + rm.width * 2.f / 3.f;
    const auto y1 = rm.y + rm.height / 3.f;
    const auto y2 = rm.y + rm.height * 2.f / 3.f;

    roundedWindowUi::surface(rl, frameRadius, sheetColor);
    strokeInsetRoundedRectangle(rl, frameRadius, thick, borderColor);
    strokeInsetRoundedRectangle(rm, 0.f, thick, borderColor);
    strokeInsetRoundedRectangle(rs, 0.f, thick, borderColor);
    smooth::line(center, tlCorner, thick, borderColor);
    smooth::line(center, trCorner, thick, borderColor);
    smooth::line(center, blCorner, thick, borderColor);
    smooth::line(center, brCorner, thick, borderColor);
    smooth::fillCircle(center, radius, borderColor);
    smooth::fillCircle(center, radius - thick, sheetColor);

    // 3 whist cells per side
    smooth::line({x1, rl.y}, {x1, rm.y}, thick, borderColor);
    smooth::line({x2, rl.y}, {x2, rm.y}, thick, borderColor);
    smooth::line({x1, rm.y + rm.height}, {x1, rl.y + rl.height}, thick, borderColor);
    smooth::line({x2, rm.y + rm.height}, {x2, rl.y + rl.height}, thick, borderColor);
    smooth::line({rl.x, y1}, {rm.x, y1}, thick, borderColor);
    smooth::line({rl.x, y2}, {rm.x, y2}, thick, borderColor);
    smooth::line({rm.x + rm.width, y1}, {rl.x + rl.width, y1}, thick, borderColor);
    smooth::line({rm.x + rm.width, y2}, {rl.x + rl.width, y2}, thick, borderColor);

    static const auto scoreTarget = fmt::format("{}", ScoreTarget);
    static const auto scoreTargetSize = ctx().fontM.MeasureText(scoreTarget, ctx().fontSizeM(), fSpace);
    ctx().fontM.DrawText(
        scoreTarget,
        {center.x - scoreTargetSize.x * 0.5f, center.y - scoreTargetSize.y * 0.5f},
        ctx().fontSizeM(),
        fSpace,
        c);

    const auto& topName = ctx().player(topId).name;
    const auto topLabel = (not ctx().isGameOver and dealerId().has_value())
        ? fmt::format("{} — {}", topName, ctx().localizeText(GameText::Dealer))
        : topName;
    const auto topLabelSize = ctx().fontM.MeasureText(topLabel, ctx().fontSizeM(), fSpace);
    const auto contractBottomY = BorderMargin + ctx().fontSizeL() * 0.8f;
    const auto topLabelY = (contractBottomY + rl.y - topLabelSize.y) * 0.5f;
    ctx().fontM.DrawText(topLabel, {center.x - topLabelSize.x * 0.5f, topLabelY}, ctx().fontSizeM(), fSpace, c);

    const auto formatSigned = [](const auto value) { return fmt::format("{}{}", value > 0 ? "+" : "", value); };
    const auto valueColor = [&](const auto value) { return value < 0 ? redColor() : (value > 0 ? greenColor() : c); };
    const auto& recordedScore = ctx().scoreSheet.score;
    const auto isInitialScore = std::empty(recordedScore);
    const auto& lastDealResult = ctx().scoreSheet.lastDealResult;
    const auto showsDealResult = not isInitialScore and (not isPractice() or not std::empty(lastDealResult));
    auto initialScore = ScoreSheet{};
    if (isInitialScore) {
        for (const auto& pid : {bottomId, leftId, topId, rightId}) { initialScore.try_emplace(pid); }
    }
    const auto& scores = isInitialScore ? initialScore : recordedScore;
    const auto makeCumulativeValues = [](const auto& values) {
        return values | rv::filter(notEqualTo(0)) | rv::partial_sum(std::plus{}) | rng::to_vector;
    };
    const auto makeValuesText = [&](const auto& values,
                                    const auto& lastDealValues,
                                    const r::Color highlightColor,
                                    const bool markTarget = false) {
        const auto cumulativeValues = makeCumulativeValues(values);
        if (std::empty(cumulativeValues)) { return std::tuple{std::string{}, std::string{}, c}; }
        const auto wasAddedLastDeal = not std::empty(lastDealValues) && lastDealValues.back() != 0;
        const auto reachedTarget = markTarget && cumulativeValues.back() == ScoreTarget;
        const auto lastText = fmt::format("{}{}", cumulativeValues.back(), reachedTarget ? ">>" : "");
        const auto prefixValues = cumulativeValues | rv::take(static_cast<long>(std::size(cumulativeValues) - 1));
        const auto prefixText
            = std::empty(prefixValues) ? std::string{} : fmt::format("{}.", fmt::join(prefixValues, "."));
        return std::tuple{prefixText, lastText, wasAddedLastDeal ? highlightColor : c};
    };
    const auto finalResult = calculateFinalResult(makeFinalScore(scores));
    const auto dealResultFontSize = ctx().fontSizeS();
    const auto dealResultGap = gap * 0.5f;
    // Keep dump lines clear of the total and last-deal result labels around the center circle.
    const auto dumpInnerDist = radius + ctx().fontSizeM() + dealResultGap + dealResultFontSize + gap - Padding;
    const auto tlIn = r::Vector2{center.x - dumpInnerDist, center.y - dumpInnerDist};
    const auto trIn = r::Vector2{center.x + dumpInnerDist, center.y - dumpInnerDist};
    const auto blIn = r::Vector2{center.x - dumpInnerDist, center.y + dumpInnerDist};
    const auto brIn = r::Vector2{center.x + dumpInnerDist, center.y + dumpInnerDist};
    static const auto emptyValues = std::vector<std::int32_t>{};
    static const auto emptyScore = Score{};

    const auto drawBox = [&](const auto& values,
                             const auto& lastVals,
                             const r::Vector2 p0,
                             const r::Vector2 p1,
                             const r::Vector2 p2,
                             const r::Vector2 p3,
                             const TextFlow flow,
                             const ShapeRotation rot,
                             const bool markTarget = false) {
        const auto [prefixText, lastText, lastColor] = makeValuesText(values, lastVals, yellowColor(), markTarget);
        drawTextInTrapezoid(
            font,
            prefixText,
            lastText,
            p0,
            p1,
            p2,
            p3,
            ctx().fontSizeS(),
            FontSpacing,
            Padding,
            flow,
            rot,
            c,
            lastColor);
    };

    for (const auto& [playerId, score] : scores) {
        const auto& lastDealScore = ctx().scoreSheet.lastDealScore.contains(playerId)
            ? ctx().scoreSheet.lastDealScore.at(playerId)
            : emptyScore;
        const auto whistPair = [&](const PlayerId& target)
            -> std::pair<const std::vector<std::int32_t>&, const std::vector<std::int32_t>&> {
            return {
                score.whists.contains(target) ? score.whists.at(target) : emptyValues,
                lastDealScore.whists.contains(target) ? lastDealScore.whists.at(target) : emptyValues};
        };
        const auto resultInfo = std::invoke(
            [&]() -> std::optional<std::tuple<std::string, r::Vector2, r::Color, std::string, r::Vector2, r::Color>> {
                if (not finalResult.contains(playerId)) { return std::nullopt; }
                const auto totalValue = finalResult.at(playerId);
                const auto dealValue = lastDealResult.contains(playerId) ? lastDealResult.at(playerId) : 0;
                const auto totalText = formatSigned(totalValue);
                const auto dealText = formatSigned(dealValue);
                return std::tuple{
                    totalText,
                    ctx().fontM.MeasureText(totalText, ctx().fontSizeM(), fSpace),
                    valueColor(totalValue),
                    dealText,
                    ctx().fontS.MeasureText(dealText, dealResultFontSize, fSpace),
                    valueColor(dealValue)};
            });

        if (playerId == bottomId) {
            drawBox(score.dump, lastDealScore.dump, bl2, br2, brIn, blIn, TextFlow::BottomToTop, ShapeRotation::Deg0);
            drawBox(
                score.pool, lastDealScore.pool, bl1, br1, br2, bl2, TextFlow::TopToBottom, ShapeRotation::Deg0, true);
            {
                const auto [w, lw] = whistPair(leftId);
                drawBox(
                    w,
                    lw,
                    bl0,
                    {x1, rl.y + rl.height},
                    {x1, rm.y + rm.height},
                    bl1,
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg0);
            }
            {
                const auto [w, lw] = whistPair(topId);
                drawBox(
                    w,
                    lw,
                    {x1, rl.y + rl.height},
                    {x2, rl.y + rl.height},
                    {x2, rm.y + rm.height},
                    {x1, rm.y + rm.height},
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg0);
            }
            {
                const auto [w, lw] = whistPair(rightId);
                drawBox(
                    w,
                    lw,
                    {x2, rl.y + rl.height},
                    br0,
                    br1,
                    {x2, rm.y + rm.height},
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg0);
            }
            if (resultInfo) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultInfo;
                const auto totalCenter = r::Vector2{center.x, center.y + radius + totalSize.y * 0.5f};
                ctx().fontM.DrawText(
                    totalText,
                    {totalCenter.x - totalSize.x * 0.5f, totalCenter.y - totalSize.y * 0.5f},
                    ctx().fontSizeM(),
                    fSpace,
                    totalColor);
                if (showsDealResult) {
                    const auto dealCenter
                        = r::Vector2{center.x, center.y + radius + totalSize.y + dealResultGap + dealSize.y * 0.5f};
                    ctx().fontS.DrawText(
                        dealText,
                        {dealCenter.x - dealSize.x * 0.5f, dealCenter.y - dealSize.y * 0.5f},
                        dealResultFontSize,
                        fSpace,
                        dealColor);
                }
            }
        } else if (playerId == topId) {
            drawBox(score.dump, lastDealScore.dump, tlIn, trIn, tr2, tl2, TextFlow::TopToBottom, ShapeRotation::Deg0);
            drawBox(
                score.pool, lastDealScore.pool, tl2, tr2, tr1, tl1, TextFlow::BottomToTop, ShapeRotation::Deg0, true);
            {
                const auto [w, lw] = whistPair(leftId);
                drawBox(w, lw, tl1, {x1, rm.y}, {x1, rl.y}, tl0, TextFlow::BottomToTop, ShapeRotation::Deg0);
            }
            {
                const auto [w, lw] = whistPair(bottomId);
                drawBox(
                    w, lw, {x1, rm.y}, {x2, rm.y}, {x2, rl.y}, {x1, rl.y}, TextFlow::BottomToTop, ShapeRotation::Deg0);
            }
            {
                const auto [w, lw] = whistPair(rightId);
                drawBox(w, lw, {x2, rm.y}, tr1, tr0, {x2, rl.y}, TextFlow::BottomToTop, ShapeRotation::Deg0);
            }
            if (resultInfo) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultInfo;
                const auto totalCenter = r::Vector2{center.x, center.y - radius - totalSize.y * 0.5f};
                ctx().fontM.DrawText(
                    totalText,
                    {totalCenter.x - totalSize.x * 0.5f, totalCenter.y - totalSize.y * 0.5f},
                    ctx().fontSizeM(),
                    fSpace,
                    totalColor);
                if (showsDealResult) {
                    const auto dealCenter
                        = r::Vector2{center.x, center.y - radius - totalSize.y - dealResultGap - dealSize.y * 0.5f};
                    ctx().fontS.DrawText(
                        dealText,
                        {dealCenter.x - dealSize.x * 0.5f, dealCenter.y - dealSize.y * 0.5f},
                        dealResultFontSize,
                        fSpace,
                        dealColor);
                }
            }
        } else if (playerId == leftId) {
            drawBox(score.dump, lastDealScore.dump, bl2, blIn, tlIn, tl2, TextFlow::BottomToTop, ShapeRotation::Deg90);
            drawBox(
                score.pool, lastDealScore.pool, bl1, bl2, tl2, tl1, TextFlow::TopToBottom, ShapeRotation::Deg90, true);
            {
                const auto [w, lw] = whistPair(topId);
                drawBox(w, lw, {rl.x, y1}, {rm.x, y1}, tl1, tl0, TextFlow::TopToBottom, ShapeRotation::Deg90);
            }
            {
                const auto [w, lw] = whistPair(rightId);
                drawBox(
                    w, lw, {rl.x, y2}, {rm.x, y2}, {rm.x, y1}, {rl.x, y1}, TextFlow::TopToBottom, ShapeRotation::Deg90);
            }
            {
                const auto [w, lw] = whistPair(bottomId);
                drawBox(w, lw, bl0, bl1, {rm.x, y2}, {rl.x, y2}, TextFlow::TopToBottom, ShapeRotation::Deg90);
            }
            if (resultInfo) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultInfo;
                const auto totalCenter = center + r::Vector2{-(radius + totalSize.y * 0.5f), 0.f};
                ctx().fontM.DrawText(
                    totalText, totalCenter, totalSize * 0.5f, rotateL, ctx().fontSizeM(), fSpace, totalColor);
                if (showsDealResult) {
                    const auto dealCenter
                        = center + r::Vector2{-(radius + totalSize.y + dealResultGap + dealSize.y * 0.5f), 0.f};
                    ctx().fontS.DrawText(
                        dealText, dealCenter, dealSize * 0.5f, rotateL, dealResultFontSize, fSpace, dealColor);
                }
            }
        } else if (playerId == rightId) {
            drawBox(score.dump, lastDealScore.dump, brIn, br2, tr2, trIn, TextFlow::BottomToTop, ShapeRotation::Deg270);
            drawBox(
                score.pool, lastDealScore.pool, br2, br1, tr1, tr2, TextFlow::TopToBottom, ShapeRotation::Deg270, true);
            {
                const auto [w, lw] = whistPair(topId);
                drawBox(
                    w,
                    lw,
                    {rm.x + rm.width, y1},
                    {rl.x + rl.width, y1},
                    tr0,
                    tr1,
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg270);
            }
            {
                const auto [w, lw] = whistPair(leftId);
                drawBox(
                    w,
                    lw,
                    {rm.x + rm.width, y2},
                    {rl.x + rl.width, y2},
                    {rl.x + rl.width, y1},
                    {rm.x + rm.width, y1},
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg270);
            }
            {
                const auto [w, lw] = whistPair(bottomId);
                drawBox(
                    w,
                    lw,
                    br1,
                    br0,
                    {rl.x + rl.width, y2},
                    {rm.x + rm.width, y2},
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg270);
            }
            if (resultInfo) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultInfo;
                const auto totalCenter = center + r::Vector2{radius + totalSize.y * 0.5f, 0.f};
                ctx().fontM.DrawText(
                    totalText, totalCenter, totalSize * 0.5f, rotateR, ctx().fontSizeM(), fSpace, totalColor);
                if (showsDealResult) {
                    const auto dealCenter
                        = center + r::Vector2{radius + totalSize.y + dealResultGap + dealSize.y * 0.5f, 0.f};
                    ctx().fontS.DrawText(
                        dealText, dealCenter, dealSize * 0.5f, rotateR, dealResultFontSize, fSpace, dealColor);
                }
            }
        }
    }
}

auto drawScoreSheet() -> void
{
    if (not ctx().scoreSheet.isVisible) { return; }
    if (isFourPlayerGame()) {
        drawFourPlayerScoreSheet();
        return;
    }

    const auto thick = getGuiButtonBorderWidth();
    const auto borderColor = getGuiColor(BORDER_COLOR_NORMAL);
    const auto sheetColor = getGuiColor(BASE_COLOR_NORMAL);
    const auto c = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
    static const auto fSize = ctx().fontSizeS();
    static const auto gap = fSize / 4.f;
    static const auto& font = ctx().fontS;
    static constexpr auto Padding = 10.0f;
    static constexpr auto fSpace = FontSpacing;
    static constexpr auto rotateL = 90.f;
    static constexpr auto rotateR = 270.f;
    static const auto center = r::Vector2{VirtualW * 0.5f, VirtualH * 0.5f};
    static const auto sheetS = center.y * 1.45f;
    static const auto sheet = r::Vector2{center.x - sheetS * 0.5f, center.y - sheetS * 0.5f};
    static const auto radius = sheetS / 20.f;
    static constexpr auto topSegmentRatio = 0.212f;
    static constexpr auto posm = topSegmentRatio;
    static constexpr auto poss = 0.5f - topSegmentRatio;
    static const auto rlSize = r::Vector2{sheetS, sheetS};
    static const auto rmSize = r::Vector2{sheetS - sheetS * posm * 2.f, sheetS - sheetS * posm};
    static const auto rsSize = r::Vector2{sheetS - sheetS * poss * 2.f, sheetS - sheetS * poss};

    static const auto a0 = r::Vector2{sheet.x, sheet.y};
    static const auto rl = r::Rectangle{a0, rlSize};
    static const auto a1 = r::Vector2{rl.x + sheetS * posm, rl.y};
    static const auto rm = r::Rectangle{a1, rmSize};
    static const auto a2 = r::Vector2{rl.x + sheetS * poss, rl.y};
    static const auto rs = r::Rectangle{a2, rsSize};
    static const auto b3 = center;
    static const auto c2 = r::Vector2{a2.x, a2.y + rsSize.y};
    static const auto bc23 = r::Vector2{(b3.x + c2.x) * 0.5f, (b3.y + c2.y) * 0.5f};
    static const auto a23 = r::Vector2{bc23.x, a2.y};
    static const auto a3 = r::Vector2{rl.x + rl.width * 0.5f, rl.y};
    static const auto c4 = r::Vector2{a2.x + rsSize.x, a2.y + rsSize.y};
    static const auto bc34 = r::Vector2{(b3.x + c4.x) * 0.5f, (b3.y + c4.y) * 0.5f};
    static const auto a34 = r::Vector2{bc34.x, a2.y};
    static const auto a4 = r::Vector2{a2.x + rsSize.x, a2.y};
    static const auto a5 = r::Vector2{a1.x + rmSize.x, a1.y};
    static const auto a6 = r::Vector2{a0.x + sheetS, a0.y};
    static const auto b0 = r::Vector2{rl.x, center.y};
    static const auto b1 = r::Vector2{rm.x, center.y};
    static const auto b5 = r::Vector2{rm.x + rm.width, center.y};
    static const auto b6 = r::Vector2{rl.x + rl.width, center.y};
    static const auto d1 = r::Vector2{a1.x, a1.y + rmSize.y};
    static const auto d3 = r::Vector2{center.x, rm.y + rm.height};
    static const auto d5 = r::Vector2{a1.x + rmSize.x, a1.y + rmSize.y};
    static constexpr auto frameRadius = 22.f;
    const auto cornerInset = std::max(thick, frameRadius * 0.34f);
    const auto e0 = r::Vector2{rl.x + cornerInset, rl.y + rl.height - cornerInset};
    static const auto e3 = r::Vector2{center.x, rl.y + rl.height};
    const auto e6 = r::Vector2{rl.x + rl.width - cornerInset, rl.y + rl.height - cornerInset};

    roundedWindowUi::surface(rl, frameRadius, sheetColor);
    strokeInsetRoundedRectangle(rl, frameRadius, thick, borderColor);
    // Hard-edged grid lines can miss every pixel center at small window scales.
    strokeInsetRoundedRectangle(rs, 0.f, thick, borderColor);
    strokeInsetRoundedRectangle(rm, 0.f, thick, borderColor);
    smooth::line(center, e0, thick, borderColor);
    smooth::line(center, e6, thick, borderColor);
    smooth::line(center, a3, thick, borderColor);
    smooth::fillCircle(center, radius, borderColor);
    smooth::fillCircle(center, radius - thick, sheetColor);
    smooth::line(b0, b1, thick, borderColor);
    smooth::line(b6, b5, thick, borderColor);
    smooth::line(e3, d3, thick, borderColor);

    static const auto scoreTarget = fmt::format("{}", ScoreTarget);
    static const auto scoreTargetSize = ctx().fontM.MeasureText(scoreTarget, ctx().fontSizeM(), fSpace);
    ctx().fontM.DrawText(
        scoreTarget,
        {center.x - scoreTargetSize.x * 0.5f, center.y - scoreTargetSize.y * 0.5f},
        ctx().fontSizeM(),
        fSpace,
        c);
    const auto formatSigned = [](const auto value) { return fmt::format("{}{}", value > 0 ? "+" : "", value); };
    const auto valueColor = [&](const auto value) { return value < 0 ? redColor() : (value > 0 ? greenColor() : c); };
    enum class ResultRotation {
        None,
        Left,
        Right,
    };
    const auto [leftId, rightId] = getOpponentIds();
    const auto& recordedScore = ctx().scoreSheet.score;
    const auto isInitialScore = std::empty(recordedScore);
    const auto& lastDealResult = ctx().scoreSheet.lastDealResult;
    const auto showsDealResult = not isInitialScore and (not isPractice() or not std::empty(lastDealResult));
    auto initialScore = ScoreSheet{};
    if (isInitialScore) {
        for (const auto& playerId : {ctx().myPlayerId, leftId, rightId}) { initialScore.try_emplace(playerId); }
    }
    const auto& scores = isInitialScore ? initialScore : recordedScore;
    const auto makeCumulativeValues = [](const auto& values) {
        return values | rv::filter(notEqualTo(0)) | rv::partial_sum(std::plus{}) | rng::to_vector;
    };
    const auto makeValuesText = [&](const auto& values,
                                    const auto& lastDealValues,
                                    const r::Color highlightColor,
                                    const bool markTarget = false) {
        const auto cumulativeValues = makeCumulativeValues(values);
        if (std::empty(cumulativeValues)) { return std::tuple{std::string{}, std::string{}, c}; }
        const auto wasAddedLastDeal = not std::empty(lastDealValues) && lastDealValues.back() != 0;
        const auto reachedTarget = markTarget && cumulativeValues.back() == ScoreTarget;
        const auto lastText = fmt::format("{}{}", cumulativeValues.back(), reachedTarget ? ">>" : "");
        const auto prefixValues = cumulativeValues | rv::take(static_cast<long>(std::size(cumulativeValues) - 1));
        const auto prefixText
            = std::empty(prefixValues) ? std::string{} : fmt::format("{}.", fmt::join(prefixValues, "."));
        return std::tuple{prefixText, lastText, wasAddedLastDeal ? highlightColor : c};
    };
    const auto rotateOffset = [](const r::Vector2 offset, const ResultRotation rotation) {
        if (rotation == ResultRotation::Right) { return r::Vector2{offset.y, -offset.x}; }
        if (rotation == ResultRotation::Left) { return r::Vector2{-offset.y, offset.x}; }
        return offset;
    };
    const auto finalResult = calculateFinalResult(makeFinalScore(scores));
    const auto dealResultFontSize = ctx().fontSizeS();
    const auto dealResultGap = gap * 0.5f;
    static const auto emptyValues = std::vector<std::int32_t>{};
    static const auto emptyScore = Score{};
    for (const auto& [playerId, score] : scores) {
        const auto& lastDealScore = ctx().scoreSheet.lastDealScore.contains(playerId)
            ? ctx().scoreSheet.lastDealScore.at(playerId)
            : emptyScore;
        const auto resultValue = std::invoke(
            [&]() -> std::optional<std::tuple<std::string, r::Vector2, r::Color, std::string, r::Vector2, r::Color>> {
                if (not finalResult.contains(playerId)) { return std::nullopt; }
                const auto totalValue = finalResult.at(playerId);
                const auto dealValue = lastDealResult.contains(playerId) ? lastDealResult.at(playerId) : 0;
                const auto totalText = formatSigned(totalValue);
                const auto dealText = formatSigned(dealValue);
                return std::tuple{
                    totalText,
                    ctx().fontM.MeasureText(totalText, ctx().fontSizeM(), fSpace),
                    valueColor(totalValue),
                    dealText,
                    ctx().fontS.MeasureText(dealText, dealResultFontSize, fSpace),
                    valueColor(dealValue)};
            });
        if (playerId == ctx().myPlayerId) {
            { // mid dump
                const auto [prefixText, lastText, lastColor]
                    = makeValuesText(score.dump, lastDealScore.dump, yellowColor());
                drawTextInTrapezoid(
                    font,
                    prefixText,
                    lastText,
                    c2,
                    c4,
                    bc34,
                    bc23,
                    ctx().fontSizeS(),
                    FontSpacing,
                    Padding,
                    TextFlow::BottomToTop,
                    ShapeRotation::Deg0,
                    c,
                    lastColor);
            }
            { // mid pool
                const auto [prefixText, lastText, lastColor]
                    = makeValuesText(score.pool, lastDealScore.pool, yellowColor(), true);
                drawTextInTrapezoid(
                    font,
                    prefixText,
                    lastText,
                    d1,
                    d5,
                    c4,
                    c2,
                    ctx().fontSizeS(),
                    FontSpacing,
                    Padding,
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg0,
                    c,
                    lastColor);
            }
            for (const auto& [toWhomWhistId, whist] : score.whists) {
                const auto& lastDealWhist = lastDealScore.whists.contains(toWhomWhistId)
                    ? lastDealScore.whists.at(toWhomWhistId)
                    : emptyValues;
                if (toWhomWhistId == leftId) { // mid whists to left
                    const auto [prefixText, lastText, lastColor] = makeValuesText(whist, lastDealWhist, yellowColor());
                    drawTextInTrapezoid(
                        font,
                        prefixText,
                        lastText,
                        e0,
                        e3,
                        d3,
                        d1,
                        ctx().fontSizeS(),
                        FontSpacing,
                        Padding,
                        TextFlow::TopToBottom,
                        ShapeRotation::Deg0,
                        c,
                        lastColor);

                } else if (toWhomWhistId == rightId) { // mid whists to right
                    const auto [prefixText, lastText, lastColor] = makeValuesText(whist, lastDealWhist, yellowColor());
                    drawTextInTrapezoid(
                        font,
                        prefixText,
                        lastText,
                        e3,
                        e6,
                        d5,
                        d3,
                        ctx().fontSizeS(),
                        FontSpacing,
                        Padding,
                        TextFlow::TopToBottom,
                        ShapeRotation::Deg0,
                        c,
                        lastColor);
                }
            }
            if (resultValue) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultValue;
                const auto totalCenter
                    = center + rotateOffset({0.f, radius + totalSize.y * 0.5f}, ResultRotation::None);
                ctx().fontM.DrawText(
                    totalText,
                    {totalCenter.x - totalSize.x * 0.5f, totalCenter.y - totalSize.y * 0.5f},
                    ctx().fontSizeM(),
                    fSpace,
                    totalColor);
                if (showsDealResult) {
                    const auto dealCenter = center
                        + rotateOffset({0.f, radius + totalSize.y + dealResultGap + dealSize.y * 0.5f},
                                       ResultRotation::None);
                    ctx().fontS.DrawText(
                        dealText,
                        {dealCenter.x - dealSize.x * 0.5f, dealCenter.y - dealSize.y * 0.5f},
                        dealResultFontSize,
                        fSpace,
                        dealColor);
                }
            }
        } else if (playerId == rightId) {
            { // right dump
                const auto [prefixText, lastText, lastColor]
                    = makeValuesText(score.dump, lastDealScore.dump, yellowColor());
                drawTextInTrapezoid(
                    font,
                    prefixText,
                    lastText,
                    bc34,
                    c4,
                    a4,
                    a34,
                    ctx().fontSizeS(),
                    FontSpacing,
                    Padding,
                    TextFlow::BottomToTop,
                    ShapeRotation::Deg270,
                    c,
                    lastColor);
            }
            { // right pool
                const auto [prefixText, lastText, lastColor]
                    = makeValuesText(score.pool, lastDealScore.pool, yellowColor(), true);
                drawTextInTrapezoid(
                    font,
                    prefixText,
                    lastText,
                    c4,
                    d5,
                    a5,
                    a4,
                    ctx().fontSizeS(),
                    FontSpacing,
                    Padding,
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg270,
                    c,
                    lastColor);
            }
            for (const auto& [toWhomWhistId, whist] : score.whists) {
                const auto& lastDealWhist = lastDealScore.whists.contains(toWhomWhistId)
                    ? lastDealScore.whists.at(toWhomWhistId)
                    : emptyValues;
                if (toWhomWhistId == ctx().myPlayerId) { // right whists to mid
                    const auto [prefixText, lastText, lastColor] = makeValuesText(whist, lastDealWhist, yellowColor());
                    drawTextInTrapezoid(
                        font,
                        prefixText,
                        lastText,
                        d5,
                        e6,
                        b6,
                        b5,
                        ctx().fontSizeS(),
                        FontSpacing,
                        Padding,
                        TextFlow::TopToBottom,
                        ShapeRotation::Deg270,
                        c,
                        lastColor);

                } else if (toWhomWhistId == leftId) { // right whists to left
                    const auto [prefixText, lastText, lastColor] = makeValuesText(whist, lastDealWhist, yellowColor());
                    drawTextInTrapezoid(
                        font,
                        prefixText,
                        lastText,
                        b5,
                        b6,
                        a6,
                        a5,
                        ctx().fontSizeS(),
                        FontSpacing,
                        Padding,
                        TextFlow::TopToBottom,
                        ShapeRotation::Deg270,
                        c,
                        lastColor);
                }
            }
            if (resultValue) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultValue;
                const auto totalCenter
                    = center + rotateOffset({0.f, radius + totalSize.y * 0.5f}, ResultRotation::Right);
                ctx().fontM.DrawText(
                    totalText, totalCenter, totalSize * 0.5f, rotateR, ctx().fontSizeM(), fSpace, totalColor);
                if (showsDealResult) {
                    const auto dealCenter = center
                        + rotateOffset({0.f, radius + totalSize.y + dealResultGap + dealSize.y * 0.5f},
                                       ResultRotation::Right);
                    ctx().fontS.DrawText(
                        dealText, dealCenter, dealSize * 0.5f, rotateR, dealResultFontSize, fSpace, dealColor);
                }
            }
        } else if (playerId == leftId) {
            { // left dump
                const auto [prefixText, lastText, lastColor]
                    = makeValuesText(score.dump, lastDealScore.dump, yellowColor());
                drawTextInTrapezoid(
                    font,
                    prefixText,
                    lastText,
                    c2,
                    bc23,
                    a23,
                    a2,
                    ctx().fontSizeS(),
                    FontSpacing,
                    Padding,
                    TextFlow::BottomToTop,
                    ShapeRotation::Deg90,
                    c,
                    lastColor);
            }
            { // left pool
                const auto [prefixText, lastText, lastColor]
                    = makeValuesText(score.pool, lastDealScore.pool, yellowColor(), true);
                drawTextInTrapezoid(
                    font,
                    prefixText,
                    lastText,
                    d1,
                    c2,
                    a2,
                    a1,
                    ctx().fontSizeS(),
                    FontSpacing,
                    Padding,
                    TextFlow::TopToBottom,
                    ShapeRotation::Deg90,
                    c,
                    lastColor);
            }
            for (const auto& [toWhomWhistId, whist] : score.whists) {
                const auto& lastDealWhist = lastDealScore.whists.contains(toWhomWhistId)
                    ? lastDealScore.whists.at(toWhomWhistId)
                    : emptyValues;
                if (toWhomWhistId == ctx().myPlayerId) { // left whists to mid
                    const auto [prefixText, lastText, lastColor] = makeValuesText(whist, lastDealWhist, yellowColor());
                    drawTextInTrapezoid(
                        font,
                        prefixText,
                        lastText,
                        e0,
                        d1,
                        b1,
                        b0,
                        ctx().fontSizeS(),
                        FontSpacing,
                        Padding,
                        TextFlow::TopToBottom,
                        ShapeRotation::Deg90,
                        c,
                        lastColor);
                } else if (toWhomWhistId == rightId) { // left whists to right
                    const auto [prefixText, lastText, lastColor] = makeValuesText(whist, lastDealWhist, yellowColor());
                    drawTextInTrapezoid(
                        font,
                        prefixText,
                        lastText,
                        b0,
                        b1,
                        a1,
                        a0,
                        ctx().fontSizeS(),
                        FontSpacing,
                        Padding,
                        TextFlow::TopToBottom,
                        ShapeRotation::Deg90,
                        c,
                        lastColor);
                }
            }
            if (resultValue) {
                const auto& [totalText, totalSize, totalColor, dealText, dealSize, dealColor] = *resultValue;
                const auto totalCenter
                    = center + rotateOffset({0.f, radius + totalSize.y * 0.5f}, ResultRotation::Left);
                ctx().fontM.DrawText(
                    totalText, totalCenter, totalSize * 0.5f, rotateL, ctx().fontSizeM(), fSpace, totalColor);
                if (showsDealResult) {
                    const auto dealCenter = center
                        + rotateOffset({0.f, radius + totalSize.y + dealResultGap + dealSize.y * 0.5f},
                                       ResultRotation::Left);
                    ctx().fontS.DrawText(
                        dealText, dealCenter, dealSize * 0.5f, rotateL, dealResultFontSize, fSpace, dealColor);
                }
            }
        }
    }

    // drawDebugDot(a0, "a0");
    // drawDebugDot(a1, "a1");
    // drawDebugDot(a2, "a2");
    // drawDebugDot(a3, "a3");
    // drawDebugDot(a4, "a4");
    // drawDebugDot(a5, "a5");
    // drawDebugDot(a6, "a6");
    // drawDebugDot(b0, "b0");
    // drawDebugDot(b1, "b1");
    // drawDebugDot(b3, "b3");
    // drawDebugDot(b5, "b5");
    // drawDebugDot(b6, "b6");
    // drawDebugDot(c2, "c2");
    // drawDebugDot(c4, "c4");
    // drawDebugDot(d1, "d1");
    // drawDebugDot(d3, "d3");
    // drawDebugDot(d5, "d5");
    // drawDebugDot(e0, "e0");
    // drawDebugDot(e3, "e3");
    // drawDebugDot(e6, "e6");
    // drawDebugDot(bc23, "bc23");
    // drawDebugDot(bc34, "bc34");
    // drawDebugDot(a23, "a23");
    // drawDebugDot(a34, "a34");
}

auto drawScoreboard() -> void
{
    if (not ctx().scoreboard.isVisible or std::size(ctx().scoreboard.table) < 2) { return; }
    static constexpr auto maxVisibleRowCount = 10.f;
    static const auto cellSize = r::Vector2{VirtualW / 10.f, layout::ListRowH};
    static auto panelView = r::Rectangle{};
    static auto panelScroll = r::Vector2{};
    const auto rowCount = std::max(2.f, static_cast<float>(std::size(ctx().scoreboard.table) - 2));
    const auto panel = cellSize
        * r::Vector2{static_cast<float>(std::size(ctx().scoreboard.table[0])), std::min(maxVisibleRowCount, rowCount)};
    const auto windowBoxSize = panel + r::Vector2{cellSize.y * 2.f, roundedWindowUi::HeaderH + cellSize.y * 4.f};
    if (r::Vector2::Zero() == ctx().scoreboard.windowBoxPos) {
        ctx().scoreboard.windowBoxPos = layout::centered(windowBoxSize.x, windowBoxSize.y);
    }
    const auto windowBox = r::Rectangle{ctx().scoreboard.windowBoxPos, windowBoxSize};
    ctx().scoreboard.windowBox = windowBox;
    ctx().scoreboard.windowBoxW = windowBox.width;
    const auto tableY = windowBox.y + roundedWindowUi::HeaderH + cellSize.y;
    const auto scrollPanel = r::Rectangle{{windowBox.x + cellSize.y, tableY + cellSize.y * 2.f}, panel};
    const auto content = r::Rectangle{
        scrollPanel.x,
        scrollPanel.y,
        scrollPanel.width - cellSize.y,
        rowCount * cellSize.y - getGuiButtonBorderWidth()};
    if (roundedWindowUi::drawChrome(WindowId::Scoreboard, windowBox, GameText::ScoreboardTitle, ScoreboardIcon)) {
        ctx().scoreboard.isVisible = false;
        return;
    }
    withGuiFont(ctx().fontS, [&] {
        roundedWindowUi::drawScrollPanel(scrollPanel, content, panelScroll, panelView);

        for (auto&& [j, row] : ctx().scoreboard.table | rv::enumerate) {
            for (auto&& [i, cell] : row | rv::enumerate) {
                const auto color = std::invoke([&] {
                    static constexpr auto GoodWinrate = 51;
                    static constexpr auto BadWinrate = 39;
                    if (cell.starts_with('+')
                        or cell.starts_with(ctx().localizeText(GameText::Win))
                        or (cell.contains('%') and std::stoi(cell) >= GoodWinrate)) {
                        return greenColor();
                    }
                    if ((cell.starts_with('-') and "-" != cell and not cell.contains('/'))
                        or cell.starts_with(ctx().localizeText(GameText::Lost))
                        or (cell.contains('%') and std::stoi(cell) <= BadWinrate)) {
                        return redColor();
                    }
                    if ("0" == cell
                        or cell.starts_with(ctx().localizeText(GameText::Draw))
                        or (cell.contains('%') and std::stoi(cell) < GoodWinrate and std::stoi(cell) > BadWinrate)) {
                        return yellowColor();
                    }
                    return getGuiColor(LABEL, TEXT_COLOR_NORMAL);
                });
                const auto cellPos = r::Vector2{
                    windowBox.x + cellSize.y + cellSize.x * static_cast<float>(i),
                    tableY + cellSize.y * static_cast<float>(j)};
                if (j == 0 or j == 1) {
                    const auto c = i == 4 and not cell.starts_with('-') ? std::string{" "} + cell : cell;
                    GuiStatusBar(r::Rectangle{cellPos, cellSize}, c.c_str());
                    continue;
                }
                if (j == 2) {
                    beginClip(
                        static_cast<int>(panelView.x),
                        static_cast<int>(panelView.y),
                        static_cast<int>(panelView.width),
                        static_cast<int>(panelView.height));
                }
                withGuiStyle(LABEL, TEXT_PADDING, GuiGetStyle(STATUSBAR, TEXT_PADDING), [&] {
                    withGuiStyle(LABEL, TEXT_COLOR_NORMAL, color, [&] {
                        const auto c = i == 4 and cell.starts_with('+') ? std::string{" "} + cell.substr(1) : cell;
                        GuiLabel(r::Rectangle{cellPos + panelScroll, cellSize}, c.c_str());
                    });
                });
            }
        }
        EndScissorMode();
    });
}

// The line under the standings, about the player: their league now and what the next one takes ("You're Gold — +130
// MMR to Platinum"), that they lead the season ("You lead the season: Champion"), or that they have no
// game in it yet
[[nodiscard]] auto ladderFooter(const LadderStandings& board, const LadderEntry& own) -> std::string
{
    if (own.league() == LEAGUE_NONE) { return ctx().localizeText(GameText::Unranked); }
    const auto next = rng::find_if(board.cutoffs(), [&](const LeagueCutoff& c) { return c.league() > own.league(); });
    if (next == rng::end(board.cutoffs())) {
        const auto text = own.league() == LEAGUE_CHAMPION ? GameText::LeagueLead : GameText::LeagueNow;
        return fmt::format(fmt::runtime(ctx().localizeText(text)), leagueText(own.league()));
    }
    return fmt::format(
        fmt::runtime(ctx().localizeText(GameText::LeagueNext)),
        leagueText(own.league()),
        std::max(1, next->mmr() - own.mmr()),
        leagueText(next->league()));
}

// The standings of everyone: the best of the season (scrolled) with the footer under it, then the player and the
// others at the table, each group under a caption. Each row: a bar at its left edge and the place, in the color of
// the league the player would get if the season ended now (hovered, they say which), the name, the badge of the
// finished seasons, the MMR.
auto drawLadderStandings(const LadderStandings& board) -> void
{
    static constexpr auto rowH = layout::ListRowH;
    static constexpr auto pad = rowH * 0.6f;
    static constexpr auto captionH = rowH * 0.8f;
    auto& menu = ctx().ladderMenu;
    withGuiFont(ctx().fontS, [&] {
        const auto badgeGap = getGuiTextSize() * 0.35f;
        // the bar of the league at the left edge of a row, and its room before the place
        const auto barW = pad * 0.25f;
        const auto barRoom = barW + pad * 0.5f;
        struct Row {
            std::string place;
            std::string name;
            std::string mmr;
            std::int32_t mmrValue{};
            League live{};
            LeagueBadge badge;
            SeasonAwards awards;
            bool isOwn{};
        };
        const auto makeRow = [&](const LadderEntry& entry) {
            return Row{
                .place = entry.place() > 0 ? fmt::format("{}.", entry.place()) : std::string{"—"},
                .name = fmt::format(" {}", entry.player_name()),
                .mmr = fmt::format("{}{}", entry.mmr() > 0 ? "+" : "", entry.mmr()),
                .mmrValue = entry.mmr(),
                .live = entry.league(),
                .badge = makeLeagueBadge(ctx().fontS, getGuiTextSize(), entry.awards()),
                .awards = entry.awards(),
                .isOwn = entry.player_id() == ctx().myPlayerId};
        };
        const auto top = board.top() | rv::transform(makeRow) | rng::to_vector;
        const auto table = board.players() | rv::transform(makeRow) | rng::to_vector;
        auto title = fmt::format(
            "{} — {} {}", ctx().localizeText(GameText::Ladder), ctx().localizeText(GameText::Season), board.season());
        const auto footer = std::empty(board.players()) ? std::string{} : ladderFooter(board, board.players(0));
        const auto empty = std::empty(top) ? ctx().localizeText(GameText::NobodyRanked) : std::string{};
        const auto topCaption = ctx().localizeText(GameText::TopOfSeason);
        const auto tableCaption = ctx().localizeText(GameText::YourTable);
        // as wide as the settings, in the same column: the names are short (`MaxPlayerNameLength`)
        constexpr auto windowW = SettingsMenu::windowBoxW;
        const auto footerH = std::empty(footer) ? 0.f : rowH * 1.5f;
        const auto restH = roundedWindowUi::HeaderH
            + pad * 2.f
            + captionH
            + rowH * 0.5f
            + captionH
            + rowH * static_cast<float>(std::ssize(table))
            + footerH;
        // the best of the season scroll in what is left of `MaxWindowBoxH`, a row at least
        const auto allTopH = rowH * static_cast<float>(std::max(1z, std::ssize(top)));
        const auto topH = std::clamp(LadderMenu::MaxWindowBoxH - restH, rowH, allTopH);
        const auto windowH = restH + topH;
        const auto windowBox = menu.placeWindowBox(windowW, windowH);
        if (roundedWindowUi::drawChrome(WindowId::Ladder, windowBox, title, LadderIcon)) {
            menu.isVisible = false;
            return;
        }
        const auto left = windowBox.x + pad;
        const auto right = windowBox.x + windowBox.width - pad;
        const auto textColor = getGuiColor(LABEL, TEXT_COLOR_NORMAL);
        const auto background = getGuiColor(BACKGROUND_COLOR);
        const auto captionColor = mutedTextColor(LABEL, background);
        // a caption over a group of rows
        const auto drawCaption = [&](const std::string& caption, const float y) {
            ctx().fontS.DrawText(
                caption,
                {left, y + (captionH - measureGuiText(caption).y) * 0.5f},
                ctx().fontSizeS(),
                FontSpacing,
                captionColor);
        };
        // the rows end at `rowRight`: the view of the scroll panel is narrower than the window by its scroll bar
        const auto drawRow = [&](const Row& row, const float y, const r::Rectangle& clip, const float rowRight) {
            const auto highlight = Fade(textColor, 0.1f);
            if (row.isOwn) { DrawRectangleRec({left - pad * 0.5f, y, rowRight - left + pad, rowH}, highlight); }
            const auto centerY = y + rowH * 0.5f;
            // the place in the color of the league it would get if the season ended now (the badge after the name is
            // of the finished seasons)
            // a bar at the left edge of the row and the place, in the color of that league, as the scheme has it
            const auto barX = left;
            if (row.live != LEAGUE_NONE) {
                smooth::fillRoundedRectangle({barX, y + rowH * 0.15f, barW, rowH * 0.7f}, 1.f, leagueColor(row.live));
            }
            const auto placeSize = measureGuiText(row.place);
            const auto placeColor = row.live != LEAGUE_NONE ? leagueColor(row.live) : textColor;
            const auto placeX = left + barRoom;
            ctx().fontS.DrawText(
                row.place, {placeX, centerY - placeSize.y * 0.5f}, ctx().fontSizeS(), FontSpacing, placeColor);
            const auto nameSize = measureGuiText(row.name);
            const auto nameX = placeX + placeSize.x;
            ctx().fontS.DrawText(
                row.name, {nameX, centerY - nameSize.y * 0.5f}, ctx().fontSizeS(), FontSpacing, textColor);
            const auto badgeRect = drawLeagueBadge(ctx().fontS, row.badge, nameX + nameSize.x + badgeGap, centerY);
            if (ownsMouse(WindowId::Ladder) and r::Mouse::GetPosition().CheckCollision(clip)) {
                showAwardsTooltip(badgeRect, row.awards, row.badge.league);
                const auto placeRect = r::Rectangle{barX, y, placeX - barX + placeSize.x, rowH};
                if (row.live != LEAGUE_NONE and r::Mouse::GetPosition().CheckCollision(placeRect)) {
                    ctx().tooltip = fmt::format(
                        fmt::runtime(ctx().localizeText(GameText::IfSeasonEndedNow)), leagueText(row.live));
                }
            }
            const auto mmrSize = measureGuiText(row.mmr);
            // the green and the red of the scheme, untinted, as everywhere else
            const auto mmrColor = row.mmrValue > 0 ? greenColor() : row.mmrValue < 0 ? redColor() : textColor;
            ctx().fontS.DrawText(
                row.mmr, {rowRight - mmrSize.x, centerY - mmrSize.y * 0.5f}, ctx().fontSizeS(), FontSpacing, mmrColor);
        };
        // the best of the season, scrolled
        const auto captionY = windowBox.y + roundedWindowUi::HeaderH + pad;
        drawCaption(topCaption, captionY);
        const auto topY = captionY + captionH;
        const auto panel = r::Rectangle{left - pad * 0.5f, topY, right - left + pad, topH};
        if (topH < allTopH) {
            const auto content
                = r::Rectangle{panel.x, panel.y, panel.width - rowH, rowH * static_cast<float>(std::ssize(top))};
            roundedWindowUi::drawScrollPanel(panel, content, menu.scroll, menu.scrollView);
        } else {
            menu.scroll = r::Vector2{};
            menu.scrollView = panel;
        }
        const auto clip = menu.scrollView;
        beginClip(
            static_cast<int>(clip.x),
            static_cast<int>(clip.y),
            static_cast<int>(clip.width),
            static_cast<int>(clip.height));
        for (auto&& [i, row] : top | rv::enumerate) {
            const auto y = topY + menu.scroll.y + rowH * static_cast<float>(i);
            if (y + rowH < clip.y or y > clip.y + clip.height) { continue; }
            drawRow(row, y, clip, clip.x + clip.width - pad * 0.5f);
        }
        if (std::empty(top)) {
            ctx().fontS.DrawText(
                empty,
                {left, topY + (rowH - measureGuiText(empty).y) * 0.5f},
                ctx().fontSizeS(),
                FontSpacing,
                textColor);
        }
        EndScissorMode();
        // the footer under a line: where the player stands in the season
        auto y = topY + topH;
        if (not std::empty(footer)) {
            y += rowH * 0.25f;
            DrawLineV({left, y}, {right, y}, Fade(textColor, 0.4f));
            y += rowH * 0.25f;
            const auto own = board.players(0).league();
            ctx().fontS.DrawText(
                footer,
                {left, y + (rowH - measureGuiText(footer).y) * 0.5f},
                ctx().fontSizeS(),
                FontSpacing,
                own == LEAGUE_NONE ? textColor : leagueColor(own));
            y += rowH;
        }
        // the player and the others at the table
        y += rowH * 0.25f;
        DrawLineV({left, y}, {right, y}, Fade(textColor, 0.4f));
        y += rowH * 0.25f;
        drawCaption(tableCaption, y);
        y += captionH;
        for (const auto& row : table) {
            drawRow(row, y, {left - pad, y, right - left + pad * 2.f, rowH}, right);
            y += rowH;
        }
    });
}

auto drawLadder() -> void
{
    auto& menu = ctx().ladderMenu;
    if (not menu.isVisible) { return; }
    if (menu.standings) {
        drawLadderStandings(*menu.standings);
        return;
    }
    struct RankedPlayer {
        PlayerName name;
        int mmr{};
        SeasonAwards awards;
    };
    auto rankedPlayers = players()
        | rv::filter(std::not_fn(&Player::isBot))
        | rv::transform([](const auto& player) { return RankedPlayer{player.name, player.totalMmr, player.awards}; })
        | rng::to_vector;
    rng::sort(rankedPlayers, [](const RankedPlayer& lhs, const RankedPlayer& rhs) {
        if (lhs.mmr != rhs.mmr) { return lhs.mmr > rhs.mmr; }
        return lhs.name < rhs.name;
    });

    static constexpr auto rowH = layout::ListRowH;
    static constexpr auto pad = rowH * 0.6f;
    static constexpr auto gap = rowH * 0.8f;
    static constexpr auto rightPad = 26.f;
    withGuiFont(ctx().fontS, [&] {
        // The ladder is of the current season, the stars are of the finished ones
        auto title = ctx().localizeText(GameText::Ladder);
        if (ctx().season > 0) { title += fmt::format(" — {} {}", ctx().localizeText(GameText::Season), ctx().season); }
        static const auto badgeGap = getGuiTextSize() * 0.35f;
        struct Row {
            std::string left;
            std::string mmr;
            int mmrValue{};
            LeagueBadge badge;
            SeasonAwards awards;
        };
        auto rows = std::vector<Row>{};
        rows.reserve(std::max(1uz, std::size(rankedPlayers)));
        for (auto&& [i, player] : rankedPlayers | rv::enumerate) {
            rows.push_back(
                {.left = fmt::format("{}. {}", i + 1, player.name),
                 .mmr = fmt::format("{}{}", player.mmr > 0 ? " " : "", player.mmr),
                 .mmrValue = player.mmr,
                 .badge = makeLeagueBadge(ctx().fontS, getGuiTextSize(), player.awards),
                 .awards = player.awards});
        }
        // as wide as the settings, in the same column: the names are short (`MaxPlayerNameLength`)
        constexpr auto windowW = SettingsMenu::windowBoxW;
        const auto rowCount = static_cast<float>(std::size(rows));
        const auto windowH = roundedWindowUi::HeaderH + pad * 2.f + rowH * rowCount;
        const auto windowBox = menu.placeWindowBox(windowW, windowH);
        const auto lineTop = windowBox.y + roundedWindowUi::HeaderH + pad;
        const auto leftColX = windowBox.x + pad;
        const auto mmrColRightX = windowBox.x + windowBox.width - rightPad;
        if (roundedWindowUi::drawChrome(WindowId::Ladder, windowBox, title, LadderIcon)) {
            menu.isVisible = false;
            return;
        }
        withGuiStyle(LABEL, TEXT_PADDING, GuiGetStyle(STATUSBAR, TEXT_PADDING), [&] {
            for (auto&& [i, row] : rows | rv::enumerate) {
                const auto rowTop = lineTop + rowH * static_cast<float>(i);
                const auto& [left, mmr, mmrValue, badge, awards] = row;
                const auto mmrTextSize = measureGuiText(mmr);
                const auto mmrTextX = mmrColRightX - mmrTextSize.x;
                const auto leftLabelW = std::max(10.f, mmrTextX - gap - leftColX);
                GuiLabel({leftColX, rowTop, leftLabelW, rowH}, left.c_str());
                // The label is left-aligned: its text starts after the border and the padding, see GetTextBounds()
                const auto leftTextEndX = leftColX
                    + getStyle(LABEL, BORDER_WIDTH)
                    + getStyle(LABEL, TEXT_PADDING)
                    + static_cast<float>(GetTextWidth(left.c_str()));
                const auto badgeRect
                    = drawLeagueBadge(ctx().fontS, badge, leftTextEndX + badgeGap, rowTop + rowH * 0.5f);
                if (ownsMouse(WindowId::Ladder)) { showAwardsTooltip(badgeRect, awards, badge.league); }
                const auto color
                    = mmrValue > 0 ? greenColor() : (mmrValue < 0 ? redColor() : getGuiColor(LABEL, TEXT_COLOR_NORMAL));
                ctx().fontS.DrawText(
                    mmr, {mmrTextX, rowTop + (rowH - mmrTextSize.y) * 0.5f}, ctx().fontSizeS(), FontSpacing, color);
            }
        });
    });
}

auto drawLastTrickOrTalonCards(const std::vector<CardNameView>& cards, const float flipScaleX) -> void
{
    if (std::empty(cards)) { return; }
    static constexpr auto y = VirtualH - BorderMargin - LastTrickOrTalonCardH;
    const auto scale = lastTrickOrTalonScale();
    const auto slotWidths = cards | rv::transform(&lastTrickOrTalonSlotWidth) | rng::to_vector;
    const auto totalWidth = lastTrickOrTalonWidth(slotWidths);
    const auto startX = LastTrickOrTalonCenterX - totalWidth * 0.5f;
    auto x = startX;
    for (const auto [i, cardName] : cards | rv::enumerate) {
        const auto slotWidth = slotWidths[i];
        const auto imageX = x + (slotWidth - LastTrickOrTalonCardW) * 0.5f;
        const auto& texture = getSmallCard(cardName).faceTexture();
        const auto sourceRec
            = r::Rectangle{0.f, 0.f, static_cast<float>(texture.width), static_cast<float>(texture.height)};
        const auto visibleWidth = LastTrickOrTalonCardW * flipScaleX;
        const auto destRec = r::Rectangle{
            imageX + (LastTrickOrTalonCardW - visibleWidth) * 0.5f, y, visibleWidth, LastTrickOrTalonCardH};
        drawScaledTexture(texture, destRec); // on whole pixels unless it turns over
        x += slotWidth;
        if ((i + 1) < std::size(cards)) { x += FontSpacing * scale; }
    }
}

auto drawLastTrickOrTalon() -> void
{
    if (ctx().lastTrickOrTalonTransition.has_value()) {
        const auto& transition = *ctx().lastTrickOrTalonTransition;
        const auto progress = static_cast<float>(
            std::clamp((emscripten_get_now() - transition.startedAt) / transition.durationMs, 0.0, 1.0));
        if (progress >= 1.0f) {
            ctx().lastTrickOrTalon = transition.to;
            ctx().lastTrickOrTalonTransition.reset();
        } else if (progress < 0.5f) {
            drawLastTrickOrTalonCards(transition.from, 1.0f - easeInOutCubic(progress * 2.0f));
            return;
        } else {
            drawLastTrickOrTalonCards(transition.to, easeInOutCubic((progress - 0.5f) * 2.0f));
            return;
        }
    }
    if (std::empty(ctx().lastTrickOrTalon)) { return; }
    const auto revealProgress = ctx().lastTrickOrTalonRevealStartedAt > 0.0
        ? static_cast<float>(std::clamp(
              (emscripten_get_now() - ctx().lastTrickOrTalonRevealStartedAt) / LastTrickOrTalonFlipDurationMs,
              0.0,
              1.0))
        : 1.0f;
    drawLastTrickOrTalonCards(ctx().lastTrickOrTalon, easeOutCubic(revealProgress));
}

[[nodiscard]] auto drawFps(const float y, const Font& font, const float fontSize, const float fontSpacing) -> float
{
    static constexpr auto borderX = VirtualW - BorderMargin;
    const auto fps = GetFPS();
    const auto fpsColor = std::invoke([&] {
        if (fps < 15) { return redColor(); }
        if (fps < 30) { return yellowColor(); }
        return greenColor();
    });
    const auto fpsText = r::Text{fmt::format(" FPS {}", fps), fontSize, fpsColor, font, fontSpacing};
    const auto fpsX = borderX - fpsText.MeasureEx().x;
    fpsText.Draw({fpsX, y});
    return fpsX;
}

auto drawPing(const r::Vector2& pos, const Font& font, const float fontSize, const float fontSpacing) -> void
{
    if (static_cast<int>(ctx().ping.rtt) == Ping::InvalidRtt) { return; }
    const auto ping = static_cast<int>(ctx().ping.rtt);
    const auto pingColor = std::invoke([&] {
        if (ping <= 200) { return greenColor(); }
        if (ping <= 600) { return yellowColor(); }
        return redColor();
    });
    const auto pingText
        = r::Text{fmt::format("PING {} MS ", ping == 0 ? 1 : ping), fontSize, pingColor, font, fontSpacing};
    const auto delimText = r::Text{"|", fontSize, getGuiColor(TEXT_COLOR_NORMAL), font, fontSpacing};
    const auto delimX = pos.x - delimText.MeasureEx().x;
    const auto pingX = delimX - pingText.MeasureEx().x;
    pingText.Draw({pingX, pos.y});
    delimText.Draw({delimX, pos.y});
}

[[nodiscard]] auto audioPeerIds() -> std::vector<std::string>
{
    auto ids = std::vector<std::string>{};
    if (not voiceAvailable()) { return ids; }
    for (const auto& [playerId, player] : ctx().players) {
        if (playerId == ctx().myPlayerId
            or player.isBot
            or not player.subscription
            or rng::contains(ctx().departedPlayers, playerId)) {
            continue;
        }
        ids.push_back(playerId);
    }
    return ids;
}

[[nodiscard]] auto peerIdsAsJson() -> std::string
{
    const auto ids = audioPeerIds();
    auto json = std::string{"["};
    for (auto&& [i, id] : ids | rv::enumerate) {
        if (i != 0) { json += ","; }
        json += fmt::format("\"{}\"", id);
    }
    json += "]";
    return json;
}

auto syncAudioPeers() -> void
{
    if (std::empty(ctx().myPlayerId)) { return; }
    const auto peersJson = peerIdsAsJson();
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    EM_ASM(
        {
            if (!Module.prefAudio) { return; }
            Module.prefAudio.setPeers(JSON.parse(UTF8ToString($0)));
        },
        peersJson.c_str());
#pragma GCC diagnostic pop
    // clang-format on
}

auto teardownAudioEngine() -> void
{
    ctx().voiceVolumeMenu.hide();
    ctx().microphone.isError = false;
    ctx().microphone.status.clear();
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
#pragma GCC diagnostic ignored "-Winvalid-pp-token"
    EM_ASM({
        Module.prefAudio?.close();
        Module.prefAudio = null;
        Module.prefAudioPendingSignals = [];
    });
#pragma GCC diagnostic pop
    // clang-format on
}

auto initAudioEngine() -> void
{
    PREF_D();
    if (std::empty(ctx().myPlayerId) or not voiceSignalingReady) { return; }
    const auto peersJson = peerIdsAsJson();
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
#pragma GCC diagnostic ignored "-Winvalid-pp-token"
    EM_ASM({
        Module.prefAudioPendingSignals = Module.prefAudioPendingSignals || [];
        if (!Module.prefAudio) {
            Module.prefAudio = (function (selfId, micMuted, voiceMuted) {
                const peers = new Map();
                const remoteReady = new Map();
                const signalQueues = new Map();
                const MaxPendingSignals = 256;
                const MaxPendingCandidates = 128;
                const MaxSignalSize = 65536;
                const peerVolumes = Module.prefVoicePeerVolumes ||= new Map();
                let micVolume = Module.prefVoiceMicVolume ?? 100;
                let capture = null;
                let rawMic = null;
                let gainInput = null;
                let micGain = null;
                let adjustedMic = null;
                let closed = false;
                let micSettled = false;
                let desiredPeers = new Set();

                function log(...args) {
                    console.log('[audio]', ...args);
                }

                function micStatus(status, error = false) {
                    Module.ccall('pref_on_microphone_status', null, ['string', 'number'], [status, Number(error)]);
                }

                let audioContext;
                try {
                    const AudioContext = window.AudioContext || window.webkitAudioContext;
                    if (AudioContext) { audioContext = new AudioContext(); }
                } catch (error) {
                    log('Cannot initialize microphone gain', error);
                }

                // The default voice path doesn't need Web Audio. Unlock it for mic attenuation on a gesture.
                function resumeMicGain() {
                    if (!closed && audioContext && audioContext.state !== 'running') {
                        audioContext.resume().catch(error => { if (!closed) { log('Cannot resume voice audio', error); } });
                    }
                }
                function playPeer(remoteId, entry) {
                    entry.audio.play().catch(error => {
                        if (peers.get(remoteId) === entry) { log('Cannot play peer audio', error); }
                    });
                }
                function onAudioGesture() {
                    resumeMicGain();
                    peers.forEach((entry, id) => {
                        if (entry.audio?.paused) { playPeer(id, entry); }
                    });
                }
                const gestureEvents = ['pointerdown', 'pointerup', 'touchend', 'keydown'];
                gestureEvents.forEach(event => window.addEventListener(event, onAudioGesture, true));
                resumeMicGain();

                function send(to, kind, data) {
                    Module.ccall('pref_on_audio_signal', null, [ 'string', 'string', 'string' ], [ to, kind, data ]);
                }

                function makeAdjustedMic() {
                    if (!audioContext || !rawMic || adjustedMic) { return; }
                    try {
                        // Mute the direct track during sender switches without starving the gain input.
                        gainInput = rawMic.clone();
                        const source = audioContext.createMediaStreamSource(new MediaStream([gainInput]));
                        micGain = audioContext.createGain();
                        const outgoing = audioContext.createMediaStreamDestination();
                        outgoing.channelCount = 1;
                        source.connect(micGain).connect(outgoing);
                        adjustedMic = outgoing.stream.getAudioTracks()[0];
                    } catch (error) {
                        gainInput?.stop();
                        gainInput = null;
                        log('Cannot set up microphone gain', error);
                    }
                }

                function sendingTrack() {
                    return micVolume > 0 && micVolume < 100 && adjustedMic ? adjustedMic : rawMic;
                }

                function updateMic() {
                    if (!rawMic) { return; }
                    const attenuated = micVolume > 0 && micVolume < 100;
                    if (attenuated) { makeAdjustedMic(); }
                    rawMic.enabled = !micMuted && micVolume === 100;
                    if (gainInput) { gainInput.enabled = !micMuted && attenuated; }
                    if (micGain) { micGain.gain.value = micMuted ? 0 : micVolume / 100; }

                    const track = sendingTrack();
                    peers.forEach(entry => {
                        if (!entry.sender || entry.targetTrack === track) { return; }
                        entry.targetTrack = track;
                        entry.sender.replaceTrack(track).catch(error => {
                            if (!closed) { log('Cannot switch microphone track', error); }
                        });
                    });
                }

                function updateMicMute() {
                    updateMic();
                    if (rawMic) { micStatus(micMuted ? 'OFF' : 'ON'); }
                }

                async function openMic() {
                    micStatus('Requesting access');
                    try {
                        const stream = await navigator.mediaDevices.getUserMedia({ audio: true, video: false });
                        if (closed) {
                            stream.getTracks().forEach(track => track.stop());
                            return null;
                        }
                        capture = stream;
                        rawMic = stream.getAudioTracks()[0];
                        if (!rawMic) { throw new Error('No microphone track'); }
                        rawMic.onended = () => { if (!closed) { micStatus('Stream ended', true); } };
                        updateMicMute();
                        return stream;
                    } catch (error) {
                        capture?.getTracks().forEach(track => track.stop());
                        capture = null;
                        if (!closed) { micStatus('Cannot open microphone: ' + error.message, true); }
                        return null;
                    }
                }
                const localStream = openMic();

                function closePeer(remoteId) {
                    const entry = peers.get(remoteId);
                    if (!entry) { return; }
                    peers.delete(remoteId);
                    if (entry.audio) {
                        entry.audio.srcObject = null;
                        entry.audio.remove();
                    }
                    entry.pc.close();
                }

                function getPeerVolume(remoteId) {
                    return peerVolumes.get(remoteId) ?? 100;
                }

                function updatePeer(remoteId, entry) {
                    if (entry?.audio) {
                        entry.audio.volume = getPeerVolume(remoteId) / 100;
                        entry.audio.muted = voiceMuted || getPeerVolume(remoteId) === 0;
                    }
                }

                async function ensurePeer(remoteId) {
                    if (closed || !remoteId || remoteId === selfId) { return null; }
                    if (peers.has(remoteId)) { return peers.get(remoteId).ready; }
                    let entry;
                    try {
                        const pc = new RTCPeerConnection({ iceServers: [{ urls: 'stun:stun.l.google.com:19302' }] });
                        const generation = Array.from(crypto.getRandomValues(new Uint32Array(4)),
                            value => value.toString(16).padStart(8, '0')).join('');
                        entry = {pc, generation, remoteGeneration: remoteReady.get(remoteId),
                            candidates: []};
                        peers.set(remoteId, entry);
                        const isCurrent = () => peers.get(remoteId) === entry;
                        pc.onicecandidate = ev => {
                            if (isCurrent() && ev.candidate) {
                                send(remoteId, 'candidate', JSON.stringify({...ev.candidate.toJSON(),
                                    prefSource: entry.generation, prefTarget: entry.remoteGeneration}));
                            }
                        };
                        pc.ontrack = ev => {
                            if (!isCurrent() || ev.track.kind !== 'audio' || entry.audio) { return; }
                            const audio = new Audio();
                            audio.autoplay = true;
                            audio.style.display = 'none';
                            entry.audio = audio;
                            updatePeer(remoteId, entry);
                            document.body.appendChild(audio);
                            audio.srcObject = ev.streams[0] ?? new MediaStream([ev.track]);
                            playPeer(remoteId, entry);
                        };
                        pc.onconnectionstatechange = () => {
                            if (!isCurrent() || !['failed', 'closed', 'disconnected'].includes(pc.connectionState)) { return; }
                            closePeer(remoteId);
                            setTimeout(() => { if (desiredPeers.has(remoteId)) { scheduleStart(remoteId); } }, 1000);
                        };
                        // Signals wait for the same connection and its outgoing track.
                        entry.ready = (async () => {
                            const stream = await localStream;
                            if (!isCurrent()) { return null; }
                            if (!stream) {
                                closePeer(remoteId);
                                return null;
                            }
                            entry.targetTrack = sendingTrack();
                            entry.sender = pc.addTrack(entry.targetTrack, stream);
                            if (selfId < remoteId) {
                                const offer = await pc.createOffer();
                                if (!isCurrent()) { return null; }
                                await pc.setLocalDescription(offer);
                                if (isCurrent()) { send(remoteId, 'offer', JSON.stringify({...offer,
                                    prefSource: entry.generation, prefTarget: entry.remoteGeneration})); }
                            } else if (isCurrent()) {
                                send(remoteId, 'ready', JSON.stringify({generation: entry.generation}));
                            }
                            return isCurrent() ? pc : null;
                        })().catch(error => {
                            if (isCurrent()) {
                                closePeer(remoteId);
                                log('Cannot start voice connection', error);
                            }
                            return null;
                        });
                        return entry.ready;
                    } catch (error) {
                        log('Cannot create voice connection', error);
                        return null;
                    }
                }

                async function handleSignal(from, kind, payload) {
                    if (!desiredPeers.has(from)) { return; }
                    const pc = await ensurePeer(from);
                    if (!pc) { return; }
                    const entry = peers.get(from);
                    if (!entry || entry.pc !== pc) { return; }
                    if (payload.prefTarget && payload.prefTarget !== entry.generation) { return; }
                    if (kind === 'offer' && payload.prefSource) {
                        // A new client waits for our ready; an initial untargeted offer can be stale.
                        if (!payload.prefTarget) {
                            if (selfId > from) {
                                send(from, 'ready', JSON.stringify({generation: entry.generation}));
                            }
                            return;
                        }
                        if (entry.remoteGeneration && entry.remoteGeneration !== payload.prefSource) {
                            closePeer(from);
                            scheduleStart(from); // advertise the replacement generation
                            return;
                        }
                        entry.remoteGeneration = payload.prefSource;
                    } else if (payload.prefSource && entry.remoteGeneration
                        && payload.prefSource !== entry.remoteGeneration) { return; }
                    if (kind === 'offer') {
                        if (pc.signalingState !== 'stable' || pc.currentRemoteDescription) { return; }
                        await pc.setRemoteDescription(payload);
                        if (peers.get(from) !== entry) { return; }
                        for (const candidate of entry.candidates.splice(0)) {
                            if (!candidate.prefSource || candidate.prefSource === entry.remoteGeneration) {
                                await pc.addIceCandidate(candidate);
                            }
                        }
                        const answer = await pc.createAnswer();
                        if (peers.get(from) !== entry) { return; }
                        await pc.setLocalDescription(answer);
                        if (peers.get(from) === entry) { send(from, 'answer', JSON.stringify({...answer,
                            prefSource: entry.generation, prefTarget: entry.remoteGeneration})); }
                        return;
                    }
                    if (kind === 'answer') {
                        if (!pc.currentRemoteDescription && pc.signalingState === 'have-local-offer') {
                            entry.remoteGeneration = payload.prefSource || entry.remoteGeneration;
                            await pc.setRemoteDescription(payload);
                            if (peers.get(from) !== entry) { return; }
                            for (const candidate of entry.candidates.splice(0)) {
                                if (!candidate.prefSource || candidate.prefSource === entry.remoteGeneration) {
                                    await pc.addIceCandidate(candidate);
                                }
                            }
                        }
                        return;
                    }
                    if (kind === 'candidate') {
                        try {
                            if (!pc.remoteDescription) {
                                if (entry.candidates.length < MaxPendingCandidates) { entry.candidates.push(payload); }
                            }
                            else { await pc.addIceCandidate(payload); }
                        } catch (e) {
                            log('Failed to add candidate', e);
                        }
                    }
                }

                // One worker per peer, even across resets. A pending browser operation cannot accumulate
                // detached promise chains when ready/bye repeatedly replaces the peer.
                function queueFor(id) {
                    let queue = signalQueues.get(id);
                    if (!queue) {
                        queue = {items: [], running: false};
                        signalQueues.set(id, queue);
                    }
                    return queue;
                }
                function pump(id, queue) {
                    if (queue.running || closed || !micSettled) { return; }
                    queue.running = true;
                    void (async () => {
                        while (!closed && desiredPeers.has(id) && queue.items.length) {
                            const item = queue.items.shift();
                            try {
                                if (item.kind === 'start') { await ensurePeer(id); }
                                else { await handleSignal(id, item.kind, item.payload); }
                            } catch (error) { if (!closed) { log('Voice signal failed', error); } }
                        }
                        queue.running = false;
                        if (!desiredPeers.has(id) && signalQueues.get(id) === queue) { signalQueues.delete(id); }
                    })();
                }
                function scheduleStart(id) {
                    if (closed || !desiredPeers.has(id)) { return; }
                    const queue = queueFor(id);
                    if (!queue.items.some(item => item.kind === 'start')) { queue.items.unshift({kind: 'start'}); }
                    pump(id, queue);
                }
                function setPeers(ids) {
                    desiredPeers = new Set(ids);
                    desiredPeers.forEach(id => { if (!peers.has(id)) { scheduleStart(id); } });
                    for (const id of peers.keys()) { if (!desiredPeers.has(id)) { closePeer(id); } }
                    for (const [id, queue] of signalQueues) {
                        if (!desiredPeers.has(id)) {
                            queue.items.length = 0;
                            remoteReady.delete(id);
                            if (!queue.running) { signalQueues.delete(id); }
                        }
                    }
                }

                function close() {
                    closed = true;
                    const remoteIds = [...peers.keys()];
                    desiredPeers.clear();
                    for (const queue of signalQueues.values()) { queue.items.length = 0; }
                    capture?.getTracks().forEach(track => track.stop());
                    gainInput?.stop();
                    adjustedMic?.stop();
                    for (const remoteId of remoteIds) {
                        try { closePeer(remoteId); } catch (error) { log('Cannot close voice peer', error); }
                    }
                    gestureEvents.forEach(event => window.removeEventListener(event, onAudioGesture, true));
                    if (audioContext) {
                        try { audioContext.close().catch(error => log('Cannot close voice audio', error)); }
                        catch (error) { log('Cannot close voice audio', error); }
                    }
                    for (const remoteId of remoteIds) {
                        try { send(remoteId, 'bye', '{}'); } catch (error) { log('Cannot send voice shutdown', error); }
                    }
                }

                // Do not create a peer/worker for each occupant while permission is pending.
                localStream.then(() => {
                    if (closed) { return; }
                    micSettled = true;
                    for (const [id, queue] of signalQueues) { pump(id, queue); }
                });

                return {
                    setPeers,
                    handleSignal: (from, kind, data) => {
                        if (closed || !desiredPeers.has(from) || typeof data !== 'string'
                            || data.length > MaxSignalSize
                            || !['offer', 'answer', 'candidate', 'ready', 'bye'].includes(kind)) { return; }
                        let payload;
                        try { payload = JSON.parse(data); } catch { return; }
                        if (!payload || typeof payload !== 'object' || Array.isArray(payload)) { return; }
                        const validGeneration = value => value === undefined
                            || (typeof value === 'string' && /^[0-9a-f]{32}$/.test(value));
                        if (!validGeneration(payload.prefSource) || !validGeneration(payload.prefTarget)) { return; }
                        if ((kind === 'offer' || kind === 'answer')
                            && (payload.type !== kind || typeof payload.sdp !== 'string')) { return; }
                        if (kind === 'candidate' && typeof payload.candidate !== 'string') { return; }
                        if (kind === 'bye') {
                            closePeer(from);
                            const queue = signalQueues.get(from);
                            if (queue) { queue.items.length = 0; }
                            remoteReady.delete(from);
                            return;
                        }
                        if (kind === 'ready') {
                            if (!(selfId < from)) { return; }
                            const generation = payload.generation;
                            if (!validGeneration(generation)) { return; }
                            if (!generation || remoteReady.get(from) === generation) { return; }
                            remoteReady.set(from, generation);
                            closePeer(from);
                            const queue = signalQueues.get(from);
                            if (queue) { queue.items.length = 0; }
                            scheduleStart(from);
                            return;
                        }
                        const queue = queueFor(from);
                        if (queue.items.length >= MaxPendingSignals) { return; }
                        queue.items.push({kind, payload});
                        pump(from, queue);
                    },
                    close,
                    getMicVolume: () => micVolume,
                    setMicVolume: volume => {
                        const attenuated = volume > 0 && volume < 100;
                        if (attenuated) {
                            if (!audioContext) { return; }
                            makeAdjustedMic();
                            if (rawMic && !adjustedMic) { return; }
                            resumeMicGain();
                        }
                        micVolume = volume;
                        Module.prefVoiceMicVolume = volume;
                        updateMic();
                    },
                    setMicMuted: mute => { micMuted = mute; updateMicMute(); },
                    getPeerVolume,
                    setPeerVolume: (id, volume) => { peerVolumes.set(id, volume); updatePeer(id, peers.get(id)); },
                    setVoiceMuted: mute => {
                        voiceMuted = mute;
                        peers.forEach((entry, id) => updatePeer(id, entry));
                    },
                    isPeerConnected: id => {
                        const entry = peers.get(id);
                        return !!entry?.audio && entry.pc.connectionState === 'connected';
                    },
                };
            })(UTF8ToString($0), $2 !== 0, $3 !== 0);
        }
        if (!Module.prefAudio) { return; }
        Module.prefAudio.setPeers(JSON.parse(UTF8ToString($1)));
        if (Module.prefAudioPendingSignals.length) {
            const pendingSignals = Module.prefAudioPendingSignals;
            Module.prefAudioPendingSignals = [];
            pendingSignals.forEach(signal => {
                Module.prefAudio.handleSignal(signal.from, signal.kind, signal.data);
            });
        }
    }, ctx().myPlayerId.c_str(), peersJson.c_str(), ctx().microphone.isMuted, ctx().voice.isMuted);
#pragma GCC diagnostic pop
// clang-format on
}

auto drawPingAndFps() -> void
{
    if (not ctx().settingsMenu.showPingAndFps) { return; }
    const auto font = GetFontDefault();
    static constexpr auto fontSize = 20.f;
    static constexpr auto fontSpacing = 2.f;
    static constexpr auto y = fontSize;
    const auto fpsX = drawFps(y, font, fontSize, fontSpacing);
    drawPing({fpsX, y}, font, fontSize, fontSpacing);
}

// Whether the browser writes the time of day with AM and PM (asked once): the time of day is written as the player is
// used to
[[nodiscard]] auto usesTwelveHourClock() -> bool
{
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    static const auto isTwelveHour = EM_ASM_INT({
        try {
            const options = new Intl.DateTimeFormat(undefined, {hour: "numeric"}).resolvedOptions();
            return options.hourCycle === "h12" || options.hourCycle === "h11" || options.hour12 === true ? 1 : 0;
        } catch (e) {
            return 0;
        }
    }) != 0;
#pragma GCC diagnostic pop
    // clang-format on
    return isTwelveHour;
}

// The time of day of the player's computer (the browser's time zone), hours and minutes
[[nodiscard]] auto timeOfDayText() -> std::string
{
    const auto now = std::time(nullptr);
    auto local = std::tm{};
    if (localtime_r(&now, &local) == nullptr) { return "--:--"; }
    if (not usesTwelveHourClock()) { return fmt::format("{:02}:{:02}", local.tm_hour, local.tm_min); }
    const auto hour = local.tm_hour % 12 == 0 ? 12 : local.tm_hour % 12;
    return fmt::format("{}:{:02} {}", hour, local.tm_min, local.tm_hour < 12 ? "AM" : "PM");
}

// 7:05 under an hour, 1:07:05 from then on
[[nodiscard]] auto gameTimeText(const double seconds) -> std::string
{
    const auto total = static_cast<long>(std::max(0.0, seconds));
    const auto hours = total / 3600;
    const auto minutes = total / 60 % 60;
    const auto secs = total % 60;
    if (hours == 0) { return fmt::format("{}:{:02}", minutes, secs); }
    return fmt::format("{}:{:02}:{:02}", hours, minutes, secs);
}

[[nodiscard]] auto isTableShown() -> bool;

// The clocks: a chip in the upper row of the toolbar, after its left buttons, of the height and the colors of the
// buttons. It shows the time of day of the player, in the lobby and at the table, and at the table the time of the
// game too, without its pauses: while the game is paused it stands still, dimmed, with the pause sign instead of the
// stopwatch, and after the end of the game it keeps the time of the whole game. Hovering a clock tells which it is.
// The time of day can be hidden in the settings; the chip then holds only the time of the game, if any.
auto drawClocks() -> void
{
    if (not ctx().isLoggedIn) { return; }
    const auto now = ctx().window.GetTime();
    const auto& clock = ctx().gameClock;
    const auto showsGame = isTableShown() and clock.hasState;
    const auto showsTime = ctx().settingsMenu.showTimeOfDay;
    if (not showsTime and not showsGame) { return; }
    const auto isPaused = showsGame and ctx().gamePause.id != 0;
    const auto timeText = timeOfDayText();
    const auto gameText = showsGame ? gameTimeText(clock.seconds(now)) : std::string{};

    const auto& font = ctx().fontM;
    const auto fontSize = ctx().fontSizeM();
    const auto& icons = ctx().fontClockIcons;
    const auto iconSize = pref::fontSize(icons);
    static constexpr auto padX = ToolbarButtonSize * 0.26f;
    static constexpr auto iconGap = ToolbarButtonSize * 0.14f;
    static constexpr auto dividerGap = ToolbarButtonSize * 0.24f;
    static constexpr auto dividerW = 2.f;
    const auto gameIcon = isPaused ? PauseIcon : StopwatchIcon;
    // the width of a clock: its icon, the gap, its time
    const auto clockWidth = [&](const char* icon, const std::string& text) {
        return icons.MeasureText(icon, iconSize, 0.f).x + iconGap + font.MeasureText(text, fontSize, FontSpacing).x;
    };
    const auto timeW = showsTime ? clockWidth(ClockIcon, timeText) : 0.f;
    const auto gameW = showsGame ? clockWidth(gameIcon, gameText) : 0.f;
    const auto hasDivider = showsTime and showsGame;
    const auto width = padX * 2.f + timeW + gameW + (hasDivider ? dividerGap * 2.f + dividerW : 0.f);
    // after the left buttons of the upper row: the voice controls (with a subscription) and the pause (at the table,
    // until the end of the game)
    const auto& pause = ctx().gamePause;
    const auto leftButtons = (voiceAvailable() ? VoiceToolbarButtons : 0)
        + (isTableShown() and pause.hasState and not ctx().isGameOver ? 1 : 0);
    const auto left = leftButtons == 0
        ? BorderMargin
        : toolbarButtonRect(leftButtons, false, false).x + ToolbarButtonSize + ToolbarButtonGap;
    // with the voice controls, the chip ends in line with the windows of the left column under it (the voice volume),
    // its clocks in the middle
    const auto boxW = voiceAvailable() ? std::max(width, layout::LeftX + layout::DialogW - left) : width;
    const auto box = r::Rectangle{left, BorderMargin, boxW, ToolbarButtonSize};
    const auto contentX = box.x + (boxW - width) * 0.5f + padX;

    const auto fill = getGuiColor(BUTTON, BASE_COLOR_NORMAL);
    const auto border = getGuiColor(BUTTON, BORDER_COLOR_NORMAL);
    const auto textColor = getGuiColor(BUTTON, TEXT_COLOR_NORMAL);
    drawRoundedButtonSurface(box, fill, border, RoundedButtonRadius, box.height * 0.5f);

    const auto centerY = box.y + box.height * 0.5f;
    // one clock from `x`, its parts centered on the middle of the chip; returns where it ends
    const auto drawClock =
        [&](const float x, const char* icon, const r::Color iconColor, const std::string& text, const r::Color color) {
            const auto iconExtent = icons.MeasureText(icon, iconSize, 0.f);
            icons.DrawText(icon, {x, centerY - iconExtent.y * 0.5f}, iconSize, 0.f, iconColor);
            const auto textX = x + iconExtent.x + iconGap;
            const auto textExtent = font.MeasureText(text, fontSize, FontSpacing);
            font.DrawText(text, {textX, centerY - textExtent.y * 0.5f}, fontSize, FontSpacing, color);
            return textX + textExtent.x;
        };
    const auto mouse = r::Mouse::GetPosition();
    const auto hovers = [&](const float left, const float right) {
        return sceneOwnsMouse() and mouse.CheckCollision(r::Rectangle{left, box.y, right - left, box.height});
    };

    // where the time of the game begins, and where its hover begins: the start of the clocks and the left edge of the
    // chip without the time of day
    auto gameLeft = contentX;
    auto gameHoverLeft = box.x;
    if (showsTime) {
        const auto timeRight = drawClock(contentX, ClockIcon, Fade(textColor, 0.7f), timeText, textColor);
        if (hovers(box.x, showsGame ? timeRight + dividerGap : box.x + box.width)) {
            ctx().tooltip = ctx().localizeText(GameText::TimeOfDay);
        }
        if (not showsGame) { return; }
        const auto dividerX = timeRight + dividerGap;
        r::Rectangle{dividerX, box.y + box.height * 0.25f, dividerW, box.height * 0.5f}.Draw(Fade(border, 0.8f));
        gameLeft = dividerX + dividerW + dividerGap;
        gameHoverLeft = dividerX;
    }
    const auto gameColor = isPaused ? r::Color{Fade(textColor, 0.55f)} : textColor;
    // paused: the sign in the full ink of the chip, the time dimmed
    const auto gameIconColor = isPaused ? textColor : r::Color{Fade(textColor, 0.7f)};
    std::ignore = drawClock(gameLeft, gameIcon, gameIconColor, gameText, gameColor);
    if (hovers(gameHoverLeft, box.x + box.width)) {
        ctx().tooltip = ctx().localizeText(isPaused ? GameText::GameTimePaused : GameText::GameTime);
    }
}

auto drawVersion() -> void
{
    if (not ctx().isLoggedIn or ctx().isGameStarted) { return; }
    static constexpr auto paddingY = BorderMargin * 0.25f;
    const auto versionText = r::Text{
        // not kept: the font takes other glyphs, in another texture, when the window changes (`rasterizeFonts`)
        fmt::format("v{}", ClientVersion),
        ctx().fontSizeS(),
        Fade(getGuiColor(TEXT_COLOR_NORMAL), 0.75f),
        ctx().fontS,
        FontSpacing};
    const auto size = versionText.MeasureEx();
    versionText.Draw({VirtualW - BorderMargin - size.x, VirtualH - size.y - paddingY});
}

auto handleCardPointer() -> void
{
    auto& press = ctx().gameInput.cardPress;
    const auto pressed = r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON);
    const auto released = r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON);
    if (pressed or not ctx().windows.isLeftGestureActive) { press.reset(); }
    if (not isTableShown() or not cardPackReady(isAtlasDeck()) or ctx().isGameFreezed or gameActionReleaseBlocked()) {
        press.reset();
        return;
    }
    if (ctx().stage == GameStage::PLAYING) {
        const auto& playerId = ctx().turnPlayerId;
        const auto canPlay = (isMyTurn() and not isSomeonePlayingOnMyBehalf()) or isMyTurnOnBehalfOfSomeone();
        if (not canPlay
            or isOfferPending()
            or ctx().gameInput.cardPlay
            or isInitialDealAnimating()
            or ctx().cardsOnTable.contains(playerId)) {
            press.reset();
            return;
        }
        const auto& hand = ctx().player(playerId).hand;
        if (pressed and sceneOwnsMouse() and cardUnderPointer(hand)) {
            press = playerId;
            ctx().windows.isCardGesture = true;
        }
        // A drag can end on another card of the same hand; this gesture never clicks a non-card control.
        if (released and std::exchange(press, std::nullopt) == playerId and mouseTargets(std::nullopt)) {
            if (const auto* card = cardUnderPointer(hand)) {
                if (isCardPlayable(hand, card->name)) {
                    // The echo, not the click, removes the card and starts its motion. A pause may win the race.
                    sendPlayCard(playerId, card->name);
                } else {
                    PREF_D("Can't play {}", PREF_V(card->name));
                }
            }
        }
        return;
    }
    press.reset();
    if (not pressed or not isMyTurn() or ctx().stage != GameStage::TALON_PICKING) { return; }
    if (not std::empty(ctx().pendingTalonReveal) or isTalonTransferAnimating()) { return; }
    handleTalonCardClick(ctx().myPlayer().hand);
}

// How a window is moved by its title bar: what every movable window has (`moving`, `grabOffset`, `windowBoxPos`,
// `windowBoxW`)
struct WindowDrag {
    bool* moving{};
    r::Vector2* grabOffset{};
    r::Vector2* windowBoxPos{};
    float windowBoxW{};
    bool hasBack{}; // a back button at the left of the title bar (`drawBackButton`)
};

[[nodiscard]] auto windowDrag(auto& window, const bool hasBack = false) -> WindowDrag
{ return {&window.moving, &window.grabOffset, &window.windowBoxPos, window.windowBoxW, hasBack}; }

// The title bar of a window, without its close button: where it is grabbed to be moved
[[nodiscard]] auto titleBarRect(const WindowDrag& drag) -> r::Rectangle
{ return roundedWindowUi::titleDragRect(*drag.windowBoxPos, drag.windowBoxW, drag.hasBack); }

// A window of the client, as the window stack sees it (see `windowTable`)
struct WindowEntry {
    WindowId id{};
    // It is shown: drawn over the scene, under the mouse, maybe taking the keys. A window that becomes open goes on
    // top of the others.
    bool (*isOpen)() = nullptr;
    // Draws it if it is open: called every frame, in the order of the stack, so that a window that does something while
    // closed too (the login keeps its fields) goes on doing it. Raygui gets the pointer only for the window that owns
    // it. Custom controls ask `ownsMouse` and keyboard controls ask `hasKeyboard`.
    void (*draw)(float reservedTop) = nullptr;
    // Where it is, after `draw`. Empty for a window that `draw` places itself (`addWindowRect`): one of several pieces
    // (the login and its switch button) or whose place is known only there.
    r::Rectangle (*rect)() = nullptr;
    // Escape closes it, when it is the topmost open window whose `close` closes it (returns true; false: not now, the
    // window under it is tried). Empty: Escape doesn't close it.
    bool (*close)() = nullptr;
    // It takes the keys (typing, Enter, Tab, the arrows): it gets them when it is the topmost open window that does
    bool takesKeys{};
    // It is moved by its title bar
    std::optional<WindowDrag> (*drag)() = nullptr;
};

[[nodiscard]] auto isTableShown() -> bool
{ return ctx().isLoggedIn and ctx().isGameStarted and ctx().areAllPlayersJoined(); }

// Every window of the client, one entry for each `WindowId`, in any order: windows that open in the same frame go on
// top in the order of the table. A new window is registered with an entry here (and its `WindowId`): the stack draws it
// over the scene, raises it when it opens or is clicked, gives it the mouse over it and, if it takes them, the keys.
inline constexpr auto windowTable = std::array<WindowEntry, WindowCount>{{
    {.id = WindowId::Login,
     .isOpen =
         [] {
             return not ctx().isLoggedIn
                 and not ctx().isLoginInProgress
                 and not ctx().signUp.isVisible
                 and not ctx().loginTerms.isVisible;
         },
     .draw = [](float) { drawLoginScreen(); },
     .takesKeys = true},
    {.id = WindowId::SignUp,
     .isOpen = [] { return not ctx().isLoggedIn and not ctx().isLoginInProgress and ctx().signUp.isVisible; },
     .draw = [](const float reservedTop) { drawSignUpScreen(reservedTop); },
     .close =
         [] {
             if (ctx().signUp.areTermsAccepted) { return false; } // Escape declines the terms, not the fields
             ctx().signUp = {}; // the login is shown again
             return true;
         },
     .takesKeys = true},
    {.id = WindowId::LoginTerms,
     .isOpen = [] { return not ctx().isLoggedIn and ctx().loginTerms.isVisible; },
     .draw = [](const float reservedTop) { drawLoginTerms(reservedTop); },
     .close =
         [] {
             declineLoginTerms();
             return true;
         },
     .takesKeys = true},
    {.id = WindowId::ScoreSheet,
     .isOpen = [] { return isTableShown() and ctx().scoreSheet.isVisible; },
     .draw =
         [](float) {
             if (isTableShown()) { drawScoreSheet(); }
         },
     .rect = [] { return scoreSheetRect(); },
     .close =
         [] {
             ctx().scoreSheet.isVisible = false;
             return true;
         }},
    {.id = WindowId::Scoreboard,
     .isOpen
     = [] { return ctx().isLoggedIn and ctx().scoreboard.isVisible and std::size(ctx().scoreboard.table) >= 2; },
     .draw =
         [](float) {
             if (ctx().isLoggedIn) { drawScoreboard(); }
         },
     .rect = [] { return ctx().scoreboard.windowBox; },
     .close =
         [] {
             ctx().scoreboard.isVisible = false;
             return true;
         },
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().scoreboard); }},
    {.id = WindowId::Ladder,
     .isOpen = [] { return ctx().isLoggedIn and ctx().ladderMenu.isVisible; },
     .draw =
         [](float) {
             if (ctx().isLoggedIn) { drawLadder(); }
         },
     .rect = [] { return ctx().ladderMenu.windowBox; },
     .close =
         [] {
             ctx().ladderMenu.isVisible = false;
             return true;
         },
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().ladderMenu); }},
    {.id = WindowId::VoiceVolume,
     .isOpen = isVoiceVolumeShown,
     .draw = [](float) { drawVoiceVolumeMenu(); },
     .rect = [] { return ctx().voiceVolumeMenu.box; },
     .close =
         [] {
             ctx().voiceVolumeMenu.hide();
             return true;
         },
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().voiceVolumeMenu); }},
    {.id = WindowId::Phrases,
     .isOpen =
         [] {
             return isTableShown()
                 and phrasesAvailable()
                 and not isDealer(ctx().myPlayerId)
                 and ctx().phrasesMenu.isVisible;
         },
     .draw =
         [](float) {
             if (isTableShown()) { drawPhrasesMenu(); }
         },
     .rect = [] { return ctx().phrasesMenu.windowBox; },
     .close =
         [] {
             ctx().phrasesMenu.isVisible = false;
             return true;
         },
     .takesKeys = true, // search the phrases or type a message
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().phrasesMenu); }},
    {.id = WindowId::Settings,
     .isOpen = [] { return ctx().settingsMenu.isVisible; },
     .draw = [](float) { drawSettingsMenu(); },
     .rect = [] { return ctx().settingsMenu.windowBox; },
     .close =
         [] {
             ctx().settingsMenu.isVisible = false;
             return true;
         },
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().settingsMenu); }},
    {.id = WindowId::Logout,
     .isOpen = [] { return ctx().isLoggedIn and ctx().logoutMessage.isVisible; },
     .draw = [](float) { drawLogoutMessage(); },
     .rect = [] { return logoutMessageRect(); },
     .close =
         [] {
             ctx().logoutMessage.isVisible = false;
             return true;
         },
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().logoutMessage); }},
    {.id = WindowId::RemoveFriend,
     .isOpen
     = [] { return ctx().isLoggedIn and not ctx().isGameStarted and ctx().friendsPanel.friendToRemove.has_value(); },
     .draw = [](float) { drawRemoveFriendConfirmation(); },
     .close =
         [] {
             ctx().friendsPanel.friendToRemove.reset();
             return true;
         },
     .takesKeys = true,
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().friendsPanel.removeConfirmation); }},
    {.id = WindowId::FindFriends,
     .isOpen = [] { return ctx().findFriendsWindow.isVisible; },
     .draw = [](float) { drawFindFriendsWindow(); },
     .rect = [] { return ctx().findFriendsWindow.windowBox; },
     .close =
         [] {
             ctx().findFriendsWindow.hide();
             return true;
         },
     .takesKeys = true, // the query, Enter
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().findFriendsWindow); }},
    {.id = WindowId::Profile,
     .isOpen = [] { return ctx().profileWindow.isVisible; },
     .draw = [](float) { drawProfileWindow(); },
     .rect = [] { return ctx().profileWindow.box; },
     .close =
         [] {
             if (ctx().profileWindow.isPending()) { return false; } // until the server answers
             ctx().profileWindow.hide();
             return true;
         },
     .takesKeys = true, // the fields, Tab, Enter
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().profileWindow, true); }},
    {.id = WindowId::DeleteAccount,
     .isOpen = [] { return ctx().deleteAccountWindow.isVisible; },
     .draw = [](float) { drawDeleteAccountWindow(); },
     .rect = [] { return ctx().deleteAccountWindow.windowBox; },
     .close =
         [] {
             if (ctx().deleteAccountWindow.isPending) { return false; } // until the server answers
             ctx().deleteAccountWindow.hide();
             return true;
         },
     .takesKeys = true, // the password, Enter
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().deleteAccountWindow); }},
    {.id = WindowId::TalonDiscard,
     .isOpen = [] { return isTableShown() and ctx().talonDiscardPopUp.isVisible; },
     .draw =
         [](float) {
             if (isTableShown()) { drawTalonDiscardPopUp(); }
         },
     .rect = [] { return talonDiscardPopUpRect(); },
     .drag = []() -> std::optional<WindowDrag> { return windowDrag(ctx().talonDiscardPopUp); }},
    {.id = WindowId::GameOver,
     .isOpen = [] { return ctx().isLoggedIn and ctx().gameOverWindow.isVisible; },
     .draw = [](float) { drawGameOverWindow(); },
     .rect = [] { return ctx().gameOverWindow.rect; },
     .close =
         [] {
             ctx().gameOverWindow.isVisible = false;
             return true;
         },
     .takesKeys = true}, // Enter is OK
    {.id = WindowId::PartyPopUp,
     .isOpen = [] { return partyPopUpItem() != 0; },
     .draw = [](float) { drawPartyPopUp(); },
     .drag = []() -> std::optional<WindowDrag> {
         if (isPartyInvitationShown() or (isPartyNoticeShown() and ctx().partyPopUp.notice.title == GameText::PARTY)) {
             return windowDrag(ctx().partyPopUp);
         }
         return std::nullopt;
     }},
    {.id = WindowId::Announcement,
     .isOpen = [] { return ctx().announcementWindow.isShownNow(ctx().isLoggedIn); },
     .draw = [](float) { drawAnnouncementWindow(); },
     .rect = [] { return ctx().announcementWindow.rect; },
     .close =
         [] {
             dismissAnnouncement();
             return true;
         },
     .takesKeys = true}, // Enter is OK
}};

// Where the entry of each window is in the table
inline constexpr auto windowSlots = std::invoke([] {
    auto slots = std::array<std::size_t, WindowCount>{};
    slots.fill(WindowCount);
    for (auto i = 0uz; i < WindowCount; ++i) { slots[windowIndex(windowTable[i].id)] = i; }
    return slots;
});

static_assert(
    std::ranges::none_of(windowSlots, [](const std::size_t slot) { return slot == WindowCount; }),
    "every window has an entry in the table, one");

[[nodiscard]] auto windowEntry(const WindowId id) -> const WindowEntry&
{ return windowTable[windowSlots[windowIndex(id)]]; }

// A window that has opened since the last look goes on top (several at once in the order of the table); where a closed
// one was drawn is forgotten
auto updateOpenWindows() -> void
{
    auto& stack = ctx().windows;
    for (const auto& window : windowTable) {
        const auto i = windowIndex(window.id);
        const auto isOpen = window.isOpen();
        if (isOpen and not stack.isOpen[i]) { raiseWindow(window.id); }
        if (not isOpen) { stack.rects[i].clear(); }
        stack.isOpen[i] = isOpen;
    }
}

// The topmost open window that is drawn under the mouse
[[nodiscard]] auto windowUnderMouse(const r::Vector2& mouse) -> std::optional<WindowId>
{
    const auto& stack = ctx().windows;
    for (const auto id : stack.order | rv::reverse) {
        const auto i = windowIndex(id);
        if (stack.isOpen[i]
            and rng::any_of(stack.rects[i], [&](const r::Rectangle& rect) { return mouse.CheckCollision(rect); })) {
            return id;
        }
    }
    return {};
}

// A button or the wheel of the mouse is used in this frame
[[nodiscard]] auto isMouseUsed() -> bool
{
    static constexpr auto buttons = std::array{MOUSE_BUTTON_LEFT, MOUSE_BUTTON_RIGHT, MOUSE_BUTTON_MIDDLE};
    return r::Mouse::GetWheelMove() != 0.f or rng::any_of(buttons, [](const int button) {
               return IsMouseButtonPressed(button) or IsMouseButtonDown(button) or IsMouseButtonReleased(button);
           });
}

// The start of a frame, before anything else sees the mouse or the keys:
// - Escape closes one window: the topmost open one that it closes. The scene gets Enter and Escape only when no
//   open window takes a key (closes on Escape or takes the keys).
// - A window that has opened since the last frame goes on top: every way of opening one is caught (a button, the
//   server: an invitation, a player who left).
// - The mouse is over the topmost open window that was drawn under it. A press there raises that window first, and
//   starts moving it when it is on its title bar: only that window moves.
// - The keys (but Escape) are of the topmost open window that takes them.
auto beginWindowFrame() -> void
{
    auto& stack = ctx().windows;
    stack.areSceneKeysFree = rng::none_of(windowTable, [](const WindowEntry& window) {
        return (window.close != nullptr or window.takesKeys) and window.isOpen();
    });
    if (r::Keyboard::IsKeyPressed(KEY_ESCAPE)) {
        for (const auto id : stack.order | rv::reverse) {
            if (const auto& window = windowEntry(id); window.close and window.isOpen() and window.close()) {
                playSound(UiSound::Close);
                break;
            }
        }
    }
    const auto mouse = r::Mouse::GetPosition();
    auto& partyPopUp = ctx().partyPopUp;
    const auto wasReplaced = partyPopUp.drawnItem != 0 and partyPopUp.drawnItem != partyPopUpItem();
    // The old item can still be on screen when it changes or expires and the next press arrives together.
    const auto pointsAtReplaced = wasReplaced and windowUnderMouse(mouse) == WindowId::PartyPopUp;
    updateOpenWindows();

    stack.isMouseActive = isMouseUsed();
    stack.hovered = windowUnderMouse(mouse);
    const auto isPressed = r::Mouse::IsButtonPressed(MOUSE_LEFT_BUTTON);
    const auto isReleased = r::Mouse::IsButtonReleased(MOUSE_LEFT_BUTTON);
    stack.isLeftGestureActive = isPressed or r::Mouse::IsButtonDown(MOUSE_LEFT_BUTTON) or isReleased;
    if (isPressed or not stack.isLeftGestureActive) {
        stack.isCardGesture = false;
        partyPopUp.replacedDuringPress = false;
        ctx().friendsPanel.invitePress.reset();
        ctx().friendsPanel.removePress.reset();
        ctx().friendsPanel.requestPress.reset();
        ctx().findFriendsWindow.requestPress.reset();
    }
    if (isPressed) {
        ctx().gamePause.suppressActionRelease = gameActionBlocked();
        ctx().gamePause.pressedId.reset();
        stack.leftPressOwner = pointsAtReplaced ? std::optional{WindowId::PartyPopUp} : stack.hovered;
        if (stack.leftPressOwner and not pointsAtReplaced) { raiseWindow(*stack.leftPressOwner); }
    }
    if (wasReplaced) {
        partyPopUp.moving = false;
        if (stack.isLeftGestureActive and stack.leftPressOwner == WindowId::PartyPopUp) {
            partyPopUp.replacedDuringPress = true;
        }
    }
    // a window that is closed is not moved anymore
    auto wasDragging = false;
    for (const auto& window : windowTable) {
        if (const auto drag = window.drag ? window.drag() : std::nullopt) {
            if (not window.isOpen()) { *drag->moving = false; }
            wasDragging = wasDragging or *drag->moving;
        }
    }
    if (isPressed and stack.hovered and not wasDragging and not partyPopUp.replacedDuringPress) {
        if (const auto& window = windowEntry(*stack.hovered); window.drag) {
            if (const auto drag = window.drag(); drag and mouse.CheckCollision(titleBarRect(*drag))) {
                *drag->moving = true;
                *drag->grabOffset = r::Vector2{mouse.x - drag->windowBoxPos->x, mouse.y - drag->windowBoxPos->y};
            }
        }
    }
    auto isDragging = false;
    for (const auto& window : windowTable) {
        const auto drag = window.drag ? window.drag() : std::nullopt;
        if (not drag or not *drag->moving) { continue; }
        *drag->windowBoxPos = r::Vector2{mouse.x - drag->grabOffset->x, mouse.y - drag->grabOffset->y};
        if (isReleased) { *drag->moving = false; }
        isDragging = true;
    }
    // the frame of the release too: what is under the mouse then isn't clicked
    stack.isDragging = wasDragging or isDragging;

    stack.keyboard.reset();
    for (const auto id : stack.order | rv::reverse) {
        if (windowEntry(id).takesKeys and stack.isOpen[windowIndex(id)]) {
            stack.keyboard = id;
            break;
        }
    }
}

// Block button and wheel input outside the owning surface. Raygui can still process keys on mouse-idle frames.
auto setGuiMouseTarget(const bool ownsPointer) -> void
{
    guiOwnsMouse = ownsPointer;
    if (ctx().windows.isDragging or (ctx().windows.isMouseActive and not guiOwnsMouse)) {
        GuiLock();
    } else {
        GuiUnlock();
    }
}

// The windows over the scene, bottom to top
auto drawWindows(const float reservedTop) -> void
{
    updateOpenWindows(); // the ones the scene has opened in this frame are on top already
    const auto order = ctx().windows.order; // a copy: a window may raise another one as it is drawn
    for (const auto id : order) {
        const auto& window = windowEntry(id);
        ctx().windows.rects[windowIndex(id)].clear();
        setGuiMouseTarget(ownsMouse(id));
        window.draw(reservedTop);
        if (window.rect and window.isOpen()) { addWindowRect(id, window.rect()); }
    }
    guiOwnsMouse = true;
    GuiUnlock();
}

// When the window is being resized: an event of a resize came soon after another (a drag, not one change of its size)
// and the last one isn't long ago. Its frames draw the glyphs and the cards made for the sizes they have, resampled,
// rather than make them for each size it passes through; the first frame after it makes them.
inline constexpr auto ResizeBurstGap = 0.25; // seconds

[[nodiscard]] auto resizeBurstUntil() -> double&
{
    static auto until = 0.0;
    return until;
}

auto noteResizeEvent() -> void
{
    static auto lastAt = -1.0;
    const auto now = ctx().window.GetTime();
    if (lastAt >= 0.0 and now - lastAt < ResizeBurstGap) { resizeBurstUntil() = now + ResizeBurstGap; }
    lastAt = now;
}

auto isResizing() -> bool
{ return ctx().window.GetTime() < resizeBurstUntil(); }

// The scale of the window among the recent ones (`KeptScales`), and what was made for the others forgotten; not the
// scales a resize passes through (`isResizing`), which would push the others out
auto noteWindowScale() -> void
{
    if (isResizing()) { return; }
    auto& scales = recentScales();
    if (not std::empty(scales) and std::abs(scales.front() - ctx().scale) < 1e-4f) { return; }
    std::erase_if(scales, [](const float scale) { return std::abs(scale - ctx().scale) < 1e-4f; });
    scales.push_front(ctx().scale);
    if (std::size(scales) > KeptScales) { scales.pop_back(); }
    forgetOldScaledTextures();
    forgetOldFontRasters();
}

auto updateDrawFrame([[maybe_unused]] void* ud) -> void
{
    ctx().keyInputs.drawnFields.clear();
    ctx().keyInputs.keepKeyboardRects.clear();
    // the frame of the size of the window: made again when it has changed (`updateWindowSize`)
    if (const auto [width, height] = frameSize();
        ctx().target.texture.width != width or ctx().target.texture.height != height) {
        ctx().target = r::RenderTexture{width, height};
    }
    // the glyphs of the fonts and the cards follow the scale of the window at once, in the frame that draws them
    // (`rasterizeFonts`; the cards as they are drawn, `isCurrent`), as they were made for it when it is a recent one
    noteWindowScale();
    rasterizeFonts();
    const auto requestedAtlas = ctx().settingsMenu.loadedDeck == "atlas";
    auto& displayedAtlas = displayedAtlasDeck();
    if (cardPackReady(requestedAtlas) or not cardPackReady(displayedAtlas)) { displayedAtlas = requestedAtlas; }
    updateMusic(ctx().sound.soundTrack);
    updatePracticeReplay();
    ctx().sound.updateDecisionSounds();
    applyPendingTalonReveal();
    applyPendingLastTrickOrTalon();
    updateTimeControl();
    if (ctx().pendingDealerScoreSheet) {
        if (ctx().scoreSheet.isVisible) {
            ctx().pendingDealerScoreSheet = false;
        } else if (
            ctx().isDealFinished
            and not ctx().isGameFreezed
            and std::empty(ctx().movingCards)
            and std::empty(ctx().trickCollections)) {
            ctx().pendingDealerScoreSheet = false;
            ctx().scoreSheet.isVisible = true;
        }
    }
    const auto waitingForCards = isTableShown() and not cardPackReady(isAtlasDeck());
    auto tableDrawn = false;
    ctx().friendsPanel.pointsAtFriendAction = false;
    if (not waitingForCards) {
        beginWindowFrame();
        handleCardPointer();
    } else {
        ctx().gameInput.cardPress.reset();
    }

    ctx().target.BeginMode();
    ctx().window.ClearBackground(getGuiColor(BACKGROUND_COLOR));
    // everything is drawn in the coordinates of the virtual screen (VirtualW x VirtualH), scaled to the pixels of the
    // frame as it is drawn: sharp at any size of the window, rather than drawn at one size and resampled
    BeginMode2D(Camera2D{.offset = {0.f, 0.f}, .target = {0.f, 0.f}, .rotation = 0.f, .zoom = ctx().scale});
    if (not waitingForCards) {
        // The scene: the table or the lobby, and the toolbar, under the windows
        // A gesture begun on a custom friend action is not a raygui click on whatever it ends over.
        setGuiMouseTarget(
            sceneOwnsMouse()
            and not ctx().friendsPanel.invitePress
            and not ctx().friendsPanel.removePress
            and not ctx().friendsPanel.requestPress);
        const auto reservedTop = drawWelcomeScreen();
        drawLogoutButton();
        if (isTableShown()) {
            tableDrawn = true;
            const auto offerRestriction = offerRuleRestriction();
            if (isPractice()) {
                auto& button = ctx().offerButton;
                button.isPossible = offerRestriction == GameText::None;
                if (not button.isPossible) { button.isVisible = false; }
            }
            drawWhistingOrMiserMenu();
            drawHowToPlayMenu();
            drawBiddingMenu();
            drawMiserCards();
            drawMyHand();
            drawOfferButton();
            drawRightHand();
            drawLeftHand();
            if (isInitialDealAnimating()) {
                // Dealing cards pass in front of the names and avatars of all active players.
                const auto seats = getTableSeats();
                drawInitialDealAnimation(seats.bottom);
                drawInitialDealAnimation(seats.right);
                drawInitialDealAnimation(seats.left);
            }
            drawPlayedCards();
            drawTrickCollections();
            drawPendingTalonReveal();
            drawTalonTransfers();
            drawTalonDiscards();
            drawScoreSheetButton();
            drawLastTrickOrTalon();
            if (isPractice()) {
                drawPracticeBadge();
            } else {
                drawDealerBadge();
            }
            if (phrasesAvailable()) { drawPhrasesButton(); }
            drawHandshakeOfferButton(offerRestriction);
            drawGamePause();
            drawTimeNotice();
        } else {
            drawConnectedPlayers();
        }
        if (ctx().isLoggedIn) {
            drawScoreboardButton();
            if (voiceAvailable()) {
                drawMicButton();
                drawVoiceButton();
                drawVoiceVolumeButton();
            }
            drawStatButton();
            drawLadderButton();
            drawClocks();
        }
        drawSettingsButton();
        drawFullScreenButton();
        drawPingAndFps();
        drawVersion();
        const auto agreementsHeight = drawAgreements(reservedTop);
        drawFriendsPanel(reservedTop, agreementsHeight);
        drawWindows(reservedTop);
        drawPendingTooltip();
        requestAvatars(); // of the players drawn in this frame
    }
    SetMouseCursor(ctx().friendsPanel.pointsAtFriendAction ? MOUSE_CURSOR_POINTING_HAND : MOUSE_CURSOR_DEFAULT);
    EndMode2D();
    ctx().target.EndMode();
    ctx().window.BeginDrawing();
    ctx().window.ClearBackground(getGuiColor(BACKGROUND_COLOR));
    // the frame is of the size it is shown in, in whole pixels: copied, not resampled
    const auto& frame = ctx().target.GetTexture();
    frame.Draw(
        r::Rectangle{0.f, 0.f, static_cast<float>(frame.width), -static_cast<float>(frame.height)}, // flip vertically
        r::Rectangle{ctx().offsetX, ctx().offsetY, static_cast<float>(frame.width), static_cast<float>(frame.height)});
    ctx().window.EndDrawing();
    static auto requestedDeck = std::string{};
    const auto firstFrame = requestedDeck.empty();
    const auto& selectedDeck = ctx().settingsMenu.loadedDeck;
    if (requestedDeck != selectedDeck) {
        requestedDeck = selectedDeck;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
        EM_ASM({ window.prefLoadCardPack(UTF8ToString($0)); }, requestedDeck.c_str());
#pragma GCC diagnostic pop
    }
    // the settings show both decks (`drawDeckSample`): both are fetched as they open, again after a failure
    static auto settingsShown = false;
    if (settingsShown != ctx().settingsMenu.isVisible) {
        settingsShown = ctx().settingsMenu.isVisible;
        if (settingsShown) {
            EM_ASM({ window.prefLoadCardSamples(); });
        }
    }
    // Keep the overlay until a frame using the displayed artwork has actually been drawn.
    static auto shownCardWait = std::string{};
    const auto cardWait = isTableShown() and (not tableDrawn or not cardPackReady(isAtlasDeck()))
        ? std::string{isAtlasDeck() ? "atlas" : "poker"}
        : std::string{};
    if (shownCardWait != cardWait) {
        shownCardWait = cardWait;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
        EM_ASM({ window.prefSetCardWait(UTF8ToString($0)); }, shownCardWait.c_str());
#pragma GCC diagnostic pop
    }
    // The loading screen of the page stays until the first screen is whole: the login (or the terms it asks for), or
    // the lobby (or the table) with the friends and the pictures it shows, not drawn bare and filled in a moment later.
    // A table waiting for its deck has a loading screen of its own (`cardWait`). Not longer than `StartTimeout`: a slow
    // server doesn't keep it.
    static constexpr auto StartTimeout = 4.0; // seconds
    static auto isStartShown = false;
    if (not isStartShown) {
        const auto hasLobby = ctx().friendsPanel.hasSnapshot and std::empty(ctx().requestedAvatars);
        // the terms of use asked for at a login (after they changed) are whole too: the login waits for them
        const auto isWhole = ctx().loginTerms.isVisible
            or (not ctx().isLoginInProgress and (not ctx().isLoggedIn or waitingForCards or hasLobby));
        if (isWhole or ctx().window.GetTime() > StartTimeout) {
            isStartShown = true;
            emscripten_run_script("window.prefHideLoadingScreen()");
        }
    }
    if (not firstFrame) { loadNextCards(); }
    endKeyInputFrame();
}

constexpr auto usage = R"(
Usage:
    client [--url=<url>] [--language=<name>] [--color-scheme=<name>] [--sign-up]

Options:
    -h --help               Show this screen.
    --url=<url>             WebSocket URL [default: ws://0.0.0.0:8080]
    --language=<name>       Language to use [default: english]. Options: english, ukrainian, russian
    --color-scheme=<name>   Color scheme to use [default: dracula]
                            Options: dracula, genesis, amber, dark, cyber, jungle, lavanda, bluish
    --sign-up               Open the sign-up, unless the player is logged in already (a link of the pages around the
                            game))";
} // namespace

auto setMicStatus(std::string status, const bool isError) -> void
{
    if (isError) {
        PREF_W("error: {}", status);
    } else {
        PREF_DD(status);
    }
    ctx().microphone.status = std::move(status);
    ctx().microphone.isError = isError;
}

} // namespace pref

// A glyph of a font is drawn as it is rasterized for the screen (`withRaster`), or for the size it is drawn at when it
// isn't the font's (text made smaller to fit, `sizedRaster`): at its place on whole pixels of the screen, a pixel of
// its atlas to a pixel of the screen, as a browser draws text, rather than resampled between pixels. Before the font is
// rasterized for a new scale (`rasterizeFonts`), resampled, but still by the place and the size of its raster: raylib's
// would take the place from the font's metrics, and a glyph whose height the hinting changed (the breve of й) would sit
// off the line.
void prefDrawTextCodepoint(
    const Font font, const int codepoint, const Vector2 position, const float fontSize, const Color tint)
{
    const auto scale = pref::frameScale();
    const auto it = pref::fontRasters().find(font.texture.id);
    if (it == std::end(pref::fontRasters())) {
        (DrawTextCodepoint)(font, codepoint, position, fontSize, tint); // raylib's: not rasterized for the screen
        return;
    }
    it->second.isDrawn = true;
    const auto* raster = &it->second;
    auto texture = font.texture;
    const auto index = static_cast<std::size_t>(GetGlyphIndex(font, codepoint));
    // not above `MaxFontScale`, as the fonts' own (`FontSource::rasterSize`): larger, resampled
    const auto size = std::max(1, static_cast<int>(std::lround(fontSize * std::min(scale, pref::MaxFontScale))));
    if (std::abs(fontSize - static_cast<float>(font.baseSize)) > 0.01f and size != raster->size) {
        if (const auto* const sized = pref::sizedRaster(font, size); sized != nullptr) {
            raster = &sized->raster;
            texture = sized->texture;
        }
    }
    if (const auto ratio = fontSize * scale / static_cast<float>(raster->size);
        std::abs(fontSize * scale - static_cast<float>(raster->size)) > 0.5f) // a raster of another size: resampled
    {
        const auto at = index * static_cast<std::size_t>(raster->phases); // the first phase
        const auto dest = Rectangle{
            position.x + raster->offsets[at].x * ratio / scale,
            position.y + raster->offsets[at].y * ratio / scale,
            raster->sizes[at].x * ratio / scale,
            raster->sizes[at].y * ratio / scale};
        DrawTexturePro(texture, raster->sources[at], dest, {0.f, 0.f}, 0.f, tint);
        return;
    }
    // the whole pixel before the pen, and the phase of the fraction after it (`SubpixelPhases`)
    const auto pen = position.x * scale;
    auto whole = std::floor(pen);
    auto phase = static_cast<int>(std::lround((pen - whole) * static_cast<float>(raster->phases)));
    if (phase == raster->phases) {
        whole += 1.f;
        phase = 0;
    }
    const auto at = index * static_cast<std::size_t>(raster->phases) + static_cast<std::size_t>(phase);
    const auto x = whole + raster->offsets[at].x;
    const auto y = std::round(position.y * scale + raster->offsets[at].y);
    const auto dest = Rectangle{x / scale, y / scale, raster->sizes[at].x / scale, raster->sizes[at].y / scale};
    DrawTexturePro(texture, raster->sources[at], dest, {0.f, 0.f}, 0.f, tint);
}

// raylib's DrawTextEx, drawing its glyphs with `prefDrawTextCodepoint`
void prefDrawTextEx(
    Font font,
    const char* const text,
    const Vector2 position,
    const float fontSize,
    const float spacing,
    const Color tint)
{
    static constexpr auto LineSpacing = 2.f; // raylib's, which the client doesn't change (SetTextLineSpacing)
    if (font.texture.id == 0) { font = GetFontDefault(); }
    const auto size = TextLength(text);
    const auto scaleFactor = fontSize / static_cast<float>(font.baseSize);
    auto offset = Vector2{0.f, 0.f};
    for (auto i = 0; std::cmp_less(i, size);) {
        auto byteCount = 0;
        const auto codepoint = GetCodepointNext(&text[i], &byteCount);
        const auto index = GetGlyphIndex(font, codepoint);
        if (codepoint == '\n') {
            offset = {0.f, offset.y + fontSize + LineSpacing};
        } else {
            if (codepoint != ' ' and codepoint != '\t') {
                prefDrawTextCodepoint(font, codepoint, {position.x + offset.x, position.y + offset.y}, fontSize, tint);
            }
            const auto advance = font.glyphs[index].advanceX == 0 ? font.recs[index].width
                                                                  : static_cast<float>(font.glyphs[index].advanceX);
            offset.x += advance * scaleFactor + spacing;
        }
        i += byteCount;
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_card_pack_ready(const int atlas) -> void
{ pref::cardPackReady(atlas != 0) = true; }

// The deck chosen on the screen that waits for cards that can't be loaded (the page's card wait), as the settings
// choose it
extern "C" EMSCRIPTEN_KEEPALIVE auto pref_select_deck(const int atlas) -> void
{ pref::loadDeck(atlas != 0 ? "atlas" : "poker"); }

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_game_sounds_ready() -> void
{ pref::ctx().sound.loadGameSounds(); }

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_microphone_status(const char* status, const int isError) -> void
{ pref::setMicStatus(status ? status : "", isError != 0); }

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_audio_signal(const char* toPlayerId, const char* kind, const char* data)
    -> void
{
    PREF_DD(toPlayerId, kind, data);
    if (not toPlayerId or not kind or not data) { return; }
    pref::sendAudioSignal(toPlayerId, kind, data);
}

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_password_credential(const char* name, const char* password) -> void
{
    if (not name or not password) { return; }
    pref::ctx().rememberedCredential.emplace(name, password);
}

// The picture the player has picked, a PNG made by the browser; empty when it couldn't read the image
extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_avatar_file(const unsigned char* data, const int size) -> void
{
    const auto bytes = data != nullptr and size > 0 ? static_cast<std::size_t>(size) : 0uz;
    pref::onAvatarFile(std::string{reinterpret_cast<const char*>(data), bytes});
}

// The selection for `listenForClipboard`, kept until ccall has read it.
extern "C" EMSCRIPTEN_KEEPALIVE auto pref_selected_text() -> const char*
{
    static auto text = std::string{};
    text = pref::selectedText();
    return text.c_str();
}

// Only after the browser has taken the text. A cut with no selection never deletes a neighbouring character.
extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_cut() -> void
{
    const auto& inputs = pref::ctx().keyInputs;
    if (inputs.wasFocused and inputs.copyRule) {
        pref::pushKeyInput({.kind = pref::KeyInput::Kind::Cut, .target = inputs.wasFocused});
    }
}

// The text pasted (`listenForClipboard`): 1 when a text field takes it
extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_paste(const char* text) -> int
{ return text != nullptr and pref::onPaste(text) ? 1 : 0; }

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_touch_text_field(
    const float cssX, const float cssY, const float canvasCssW, const float canvasCssH) -> int
{ return pref::onTouchTextField(cssX, cssY, canvasCssW, canvasCssH); }

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_text_input(
    const char* text, const int anchorUtf16, const int cursorUtf16, const int isComposing) -> void
{
    if (text == nullptr) { return; }
    pref::onMobileTextInput(text, anchorUtf16, cursorUtf16, isComposing != 0);
}

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_form_key(const int kind) -> void
{ pref::onMobileFormKey(kind); }

extern "C" EMSCRIPTEN_KEEPALIVE auto pref_on_mobile_input_focus(const int isFocused) -> void
{ pref::ctx().keyInputs.isMobileInputActive = isFocused != 0; }

int main(const int argc, const char* const argv[])
{
    spdlog::set_pattern("[%^%l%$][%!] %v");
    pref::setLogLevel();
    auto& ctx = pref::ctx();
    pref::updateWindowSize();
    EnableEventWaiting();
    pref::loadFromLocalStoragePlayerId();
    pref::loadFromLocalStorageAuthToken();
    pref::loadFromLocalStoragePlayerName();
    ctx.microphone.isMuted = pref::loadFromLocalStorage(pref::MicMutedStorageKey) != "false";
    ctx.voice.isMuted = pref::loadFromLocalStorage(pref::VoiceMutedStorageKey) != "false";
    ctx.practiceDecisionOdds = pref::loadFromLocalStorage(pref::PracticeDecisionOddsStorageKey) == "true";
    ctx.settingsMenu.showPingAndFps = not std::empty(pref::loadFromLocalStorage("show_ping_and_fps"));
    ctx.settingsMenu.showTimeOfDay = std::empty(pref::loadFromLocalStorage("show_time_of_day"));
    ctx.settingsMenu.music = std::empty(pref::loadFromLocalStorage("music"));
    ctx.settingsMenu.soundEffects = std::empty(pref::loadFromLocalStorage("sound_effects"));
    const auto voiceKey = fmt::format("{}{}", pref::LocalStoragePrefix, pref::VoiceChatStorageKey);
    // clang-format off
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdollar-in-identifier-extension"
    ctx.settingsMenu.voiceChat = EM_ASM_INT({
        try {
            return localStorage.getItem(UTF8ToString($0)) === 'true' ? 1 : 0;
        } catch (error) {
            console.warn('Cannot read voice setting', error);
            return 0;
        }
    }, voiceKey.c_str()) != 0;
#pragma GCC diagnostic pop
    // clang-format on
    const auto args = docopt::docopt(pref::usage, {std::next(argv), std::next(argv, argc)});
    ctx.url = args.at("--url").asString();
    const auto lang = pref::loadFromLocalStorage("language");
    pref::loadLang(not std::empty(lang) ? lang : args.at("--language").asString());
    GuiLoadStyleDefault();
    const auto colorScheme = pref::loadFromLocalStorage("color_scheme");
    pref::loadColorScheme(not std::empty(colorScheme) ? colorScheme : args.at("--color-scheme").asString());
    pref::loadDeck(pref::loadFromLocalStorage("deck"));
    ctx.initialFont = GuiGetFont();
    pref::loadFonts();
    pref::loadCardShineShader();
    const auto resize
        = []([[maybe_unused]] const int eventType, [[maybe_unused]] const auto* e, [[maybe_unused]] void* ud) {
              pref::noteResizeEvent();
              pref::updateWindowSize();
              // A frame at once, of the new size: a canvas that changes its size is cleared, and the browser would show
              // it empty until the next frame, or a frame before it resampled, which jumps when the next one comes. It
              // is a frame like the others (the input it takes is taken once: raylib sees it taken at its end).
              pref::updateDrawFrame(nullptr);
              return EM_TRUE;
          };
    emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, resize);
    emscripten_set_fullscreenchange_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, resize);
    // the keys for the text fields, in order and with every repeat (`editTextField`)
    emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, pref::onKeyDown);
    emscripten_set_keypress_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, pref::onKeyPress);
    pref::listenForClipboard();
    if (not std::empty(ctx.myPlayerId) and not std::empty(ctx.authToken)) {
        ctx.isLoginInProgress = true;
        pref::setupWebsocket();
    } else if (args.at("--sign-up").asBool()) {
        ctx.signUp.show(); // the pages around the game send the ones who come to play, mostly without an account
    }
    emscripten_set_main_loop_arg(pref::updateDrawFrame, nullptr, pref::FramesPerSecond, true);
    emscripten_websocket_deinitialize();
    return 0;
}
