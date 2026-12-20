// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

// Shapes with smooth edges. raylib draws its shapes as triangles with hard edges, and the game is drawn into a render
// texture without multisampling, so a circle, a rounded corner or a slanted line is jagged. These draw the same shapes
// with a soft edge in their geometry: the shape shrunk by half a pixel in its color, then a strip of one pixel around
// it that fades to transparent (as NanoVG does). Nothing but the vertices: no shader, the same on the web and natively,
// in the batch of raylib with the rest.

#include <raylib.h>
#include <rlgl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <utility>
#include <vector>

namespace pref::smooth {

// The width of the soft edge, in pixels of the virtual screen
inline auto Feather = 1.f; // set to a pixel of the window (`updateWindowSize`)

namespace detail {

[[nodiscard]] inline auto add(const Vector2 a, const Vector2 b) noexcept -> Vector2
{ return {a.x + b.x, a.y + b.y}; }
[[nodiscard]] inline auto sub(const Vector2 a, const Vector2 b) noexcept -> Vector2
{ return {a.x - b.x, a.y - b.y}; }
[[nodiscard]] inline auto mul(const Vector2 a, const float k) noexcept -> Vector2
{ return {a.x * k, a.y * k}; }

[[nodiscard]] inline auto transparent(Color color) noexcept -> Color
{
    color.a = 0;
    return color;
}

[[nodiscard]] inline auto faded(Color color, const float alpha) noexcept -> Color
{
    color.a = static_cast<unsigned char>(std::lround(static_cast<float>(color.a) * std::clamp(alpha, 0.f, 1.f)));
    return color;
}

// The triangles of one shape, in the batch of raylib: as `DrawTriangleFan` draws them, quads of the texture of the
// shapes whose last two vertices are the same
class Triangles {
public:
    explicit Triangles(const int count)
    {
        rlCheckRenderBatchLimit(count * 4);
        const auto texture = GetShapesTexture();
        const auto rect = GetShapesTextureRectangle();
        texCoord
            = {(rect.x + rect.width * 0.5f) / static_cast<float>(texture.width),
               (rect.y + rect.height * 0.5f) / static_cast<float>(texture.height)};
        rlSetTexture(texture.id);
        rlBegin(RL_QUADS);
    }

    Triangles(const Triangles&) = delete;
    auto operator=(const Triangles&) -> Triangles& = delete;

    ~Triangles()
    {
        rlEnd();
        rlSetTexture(0);
    }

    // In any order: turned to the one raylib draws (it culls the others)
    auto add(const Vector2 a, const Color ca, Vector2 b, Color cb, Vector2 c, Color cc) const -> void
    {
        const auto cross = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (cross > 0.f) {
            std::swap(b, c);
            std::swap(cb, cc);
        }
        vertex(a, ca);
        vertex(b, cb);
        vertex(b, cb);
        vertex(c, cc);
    }

private:
    auto vertex(const Vector2 p, const Color color) const -> void
    {
        rlColor4ub(color.r, color.g, color.b, color.a);
        rlTexCoord2f(texCoord.x, texCoord.y);
        rlVertex2f(p.x, p.y);
    }

    Vector2 texCoord{};
};

// Where the points of a closed outline move to when it grows by 1: along the normals of the vertices, outwards, the
// longer at a corner the sharper it is (a miter, limited)
[[nodiscard]] inline auto outwardMiters(const std::span<const Vector2> points) -> std::vector<Vector2>
{
    const auto n = std::size(points);
    auto area = 0.f;
    for (auto i = 0uz; i < n; ++i) {
        const auto& p = points[i];
        const auto& q = points[(i + 1) % n];
        area += p.x * q.y - q.x * p.y;
    }
    const auto side = area < 0.f ? -1.f : 1.f; // the outward normal of an edge, of either order of the points
    const auto edgeNormal = [&](const Vector2 from, const Vector2 to) {
        const auto d = sub(to, from);
        const auto length = std::hypot(d.x, d.y);
        if (length <= 0.f) { return Vector2{}; }
        return Vector2{d.y / length * side, -d.x / length * side};
    };
    auto miters = std::vector<Vector2>(n);
    for (auto i = 0uz; i < n; ++i) {
        const auto before = edgeNormal(points[(i + n - 1) % n], points[i]);
        const auto after = edgeNormal(points[i], points[(i + 1) % n]);
        const auto isNone = [](const Vector2 v) { return v.x == 0.f and v.y == 0.f; };
        if (isNone(before) or isNone(after)) { // a point given twice: the normal of the other edge
            miters[i] = isNone(before) ? after : before;
            continue;
        }
        auto m = add(before, after);
        const auto length2 = m.x * m.x + m.y * m.y;
        if (length2 <= 1e-6f) { // the outline turns back
            miters[i] = after;
            continue;
        }
        // the length that moves both edges by 1: 1 / cos(half the angle), at most 4
        static constexpr auto MaxMiter = 4.f;
        m = mul(m, 2.f / length2);
        const auto length = std::hypot(m.x, m.y);
        if (length > MaxMiter) { m = mul(m, MaxMiter / length); }
        miters[i] = m;
    }
    return miters;
}

} // namespace detail

// A convex polygon, its points in order (either way round)
inline auto fillConvexPolygon(const std::span<const Vector2> points, const Color color) -> void
{
    using namespace detail;
    const auto n = std::size(points);
    if (n < 3 or color.a == 0) { return; }
    const auto miters = outwardMiters(points);
    auto inner = std::vector<Vector2>(n);
    auto outer = std::vector<Vector2>(n);
    for (auto i = 0uz; i < n; ++i) {
        inner[i] = sub(points[i], mul(miters[i], Feather * 0.5f));
        outer[i] = add(points[i], mul(miters[i], Feather * 0.5f));
    }
    const auto clear = transparent(color);
    const auto triangles = Triangles{static_cast<int>(n - 2 + n * 2)};
    for (auto i = 1uz; i + 1 < n; ++i) { triangles.add(inner[0], color, inner[i], color, inner[i + 1], color); }
    for (auto i = 0uz; i < n; ++i) {
        const auto j = (i + 1) % n;
        triangles.add(inner[i], color, inner[j], color, outer[j], clear);
        triangles.add(inner[i], color, outer[j], clear, outer[i], clear);
    }
}

namespace detail {

template<typename ColorAt>
inline auto strokeClosed(const std::span<const Vector2> points, const float thick, const ColorAt& colorAt) -> void
{
    const auto n = std::size(points);
    if (n < 3 or thick <= 0.f) { return; }
    const auto core = std::max(0.f, (thick - Feather) * 0.5f); // half of the part in the full color
    const auto miters = outwardMiters(points);
    const auto at = [&](const std::size_t i, const float offset) { return add(points[i], mul(miters[i], offset)); };
    const auto triangles = Triangles{static_cast<int>(n * (core > 0.f ? 6 : 4))};
    for (auto i = 0uz; i < n; ++i) {
        const auto j = (i + 1) % n;
        const auto colorI = colorAt(i);
        const auto colorJ = colorAt(j);
        // A line thinner than the soft edge is as wide as it, and fainter.
        const auto shownI = thick < Feather ? faded(colorI, thick / Feather) : colorI;
        const auto shownJ = thick < Feather ? faded(colorJ, thick / Feather) : colorJ;
        const auto clearI = transparent(colorI);
        const auto clearJ = transparent(colorJ);
        const auto strip = [&](const float from,
                               const Color fromI,
                               const Color fromJ,
                               const float to,
                               const Color toI,
                               const Color toJ) {
            triangles.add(at(i, from), fromI, at(j, from), fromJ, at(j, to), toJ);
            triangles.add(at(i, from), fromI, at(j, to), toJ, at(i, to), toI);
        };
        if (core > 0.f) { strip(-core, shownI, shownJ, core, shownI, shownJ); }
        strip(core, shownI, shownJ, core + Feather, clearI, clearJ);
        strip(-core, shownI, shownJ, -core - Feather, clearI, clearJ);
    }
}

} // namespace detail

// A closed outline, `thick` wide, centered on the points
inline auto strokeClosed(const std::span<const Vector2> points, const float thick, const Color color) -> void
{
    if (color.a == 0) { return; }
    detail::strokeClosed(points, thick, [color](std::size_t) { return color; });
}

// One color per point, interpolated along each edge (including the closing edge)
inline auto strokeClosed(const std::span<const Vector2> points, const float thick, const std::span<const Color> colors)
    -> void
{
    if (std::size(colors) != std::size(points)) { return; }
    detail::strokeClosed(points, thick, [&](const std::size_t i) { return colors[i]; });
}

// A filled triangle
inline auto fillTriangle(const Vector2 a, const Vector2 b, const Vector2 c, const Color color) -> void
{
    const auto points = std::array{a, b, c};
    fillConvexPolygon(points, color);
}

// A straight line, `thick` wide, with square ends
inline auto line(const Vector2 from, const Vector2 to, const float thick, const Color color) -> void
{
    using namespace detail;
    const auto d = sub(to, from);
    const auto length = std::hypot(d.x, d.y);
    if (length <= 0.f) { return; }
    // a line thinner than the soft edge is as wide as it, and fainter
    const auto width = std::max(thick, Feather);
    const auto normal = Vector2{-d.y / length * width * 0.5f, d.x / length * width * 0.5f};
    const auto points = std::array{add(from, normal), add(to, normal), sub(to, normal), sub(from, normal)};
    fillConvexPolygon(points, thick < Feather ? faded(color, thick / Feather) : color);
}

// A plus rotated clockwise by `angle` radians, with one soft edge around its silhouette.
inline auto cross(const Vector2 center, const float arm, const float thick, const float angle, const Color color)
    -> void
{
    using namespace detail;
    if (arm <= 0.f or thick <= 0.f or color.a == 0) { return; }
    const auto half = std::min(std::max(thick, Feather) * 0.5f, arm);
    const auto shown = thick < Feather ? faded(color, thick / Feather) : color;
    const auto clear = transparent(color);
    const auto cosine = std::cos(angle);
    const auto sine = std::sin(angle);
    const auto outline = [&](const float tip, const float side) {
        auto points = std::array<Vector2, 12>{
            {{-side, -tip},
             {side, -tip},
             {side, -side},
             {tip, -side},
             {tip, side},
             {side, side},
             {side, tip},
             {-side, tip},
             {-side, side},
             {-tip, side},
             {-tip, -side},
             {-side, -side}}};
        for (auto& [x, y] : points) {
            const auto rotated = Vector2{cosine * x - sine * y, sine * x + cosine * y};
            x = center.x + rotated.x;
            y = center.y + rotated.y;
        }
        return points;
    };
    const auto soft = Feather * 0.5f;
    const auto inner = outline(std::max(0.f, arm - soft), std::max(0.f, half - soft));
    const auto outer = outline(arm + soft, half + soft);
    const auto triangles = Triangles{static_cast<int>(inner.size() * 3)};
    for (auto i = 0uz; i < inner.size(); ++i) {
        const auto j = (i + 1) % inner.size();
        triangles.add(center, shown, inner[i], shown, inner[j], shown);
        triangles.add(inner[i], shown, inner[j], shown, outer[j], clear);
        triangles.add(inner[i], shown, outer[j], clear, outer[i], clear);
    }
}

// The points of a circle: about one every 2 pixels
[[nodiscard]] inline auto circlePoints(const Vector2 center, const float radius) -> std::vector<Vector2>
{
    const auto count = std::clamp(static_cast<int>(std::ceil(radius * std::numbers::pi_v<float>)), 12, 256);
    auto points = std::vector<Vector2>{};
    points.reserve(static_cast<std::size_t>(count));
    for (auto i = 0; i < count; ++i) {
        const auto angle = 2.f * std::numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(count);
        points.push_back({center.x + std::cos(angle) * radius, center.y + std::sin(angle) * radius});
    }
    return points;
}

inline auto fillCircle(const Vector2 center, const float radius, const Color color) -> void
{
    if (radius <= 0.f) { return; }
    fillConvexPolygon(circlePoints(center, radius), color);
}

// A ring between the two radii (as `DrawRing` of a whole circle)
inline auto ring(const Vector2 center, const float innerRadius, const float outerRadius, const Color color) -> void
{
    if (outerRadius <= innerRadius) { return; }
    strokeClosed(circlePoints(center, (innerRadius + outerRadius) * 0.5f), outerRadius - innerRadius, color);
}

// A part of a ring between the two radii, from the angle `startAngle` to `endAngle` (in radians, clockwise on the
// screen from the right: -pi/2 is the top), with soft edges at its ends too. A whole turn or more is the whole ring.
inline auto arc(
    const Vector2 center,
    const float innerRadius,
    const float outerRadius,
    const float startAngle,
    const float endAngle,
    const Color color) -> void
{
    using namespace detail;
    const auto sweep = endAngle - startAngle;
    if (outerRadius <= innerRadius or sweep == 0.f or color.a == 0) { return; }
    if (std::abs(sweep) >= 2.f * std::numbers::pi_v<float>) {
        ring(center, innerRadius, outerRadius, color);
        return;
    }
    const auto thick = outerRadius - innerRadius;
    // a ring thinner than the soft edge is as wide as it, and fainter
    const auto shown = thick < Feather ? faded(color, thick / Feather) : color;
    const auto middle = (innerRadius + outerRadius) * 0.5f;
    const auto core = std::max(0.f, (thick - Feather) * 0.5f); // half of the part in the full color
    const auto clear = transparent(color);
    // about one segment every 2 pixels of the outer edge
    const auto count = std::clamp(static_cast<int>(std::ceil(std::abs(sweep) * outerRadius * 0.5f)), 2, 256);
    const auto at = [&](const float angle, const float radius) {
        return Vector2{center.x + std::cos(angle) * radius, center.y + std::sin(angle) * radius};
    };
    const auto triangles = Triangles{count * (core > 0.f ? 6 : 4) + 2 * 6};
    for (auto i = 0; i < count; ++i) {
        const auto a0 = startAngle + sweep * static_cast<float>(i) / static_cast<float>(count);
        const auto a1 = startAngle + sweep * static_cast<float>(i + 1) / static_cast<float>(count);
        const auto strip = [&](const float from, const Color fromColor, const float to, const Color toColor) {
            triangles.add(at(a0, from), fromColor, at(a1, from), fromColor, at(a1, to), toColor);
            triangles.add(at(a0, from), fromColor, at(a1, to), toColor, at(a0, to), toColor);
        };
        if (core > 0.f) { strip(middle - core, shown, middle + core, shown); }
        strip(middle + core, shown, middle + core + Feather, clear);
        strip(middle - core, shown, middle - core - Feather, clear);
    }
    // the ends fade out along the ring, beyond the angles
    const auto direction = sweep > 0.f ? 1.f : -1.f;
    for (const auto& [angle, side] : {std::pair{startAngle, -direction}, std::pair{endAngle, direction}}) {
        const auto tangent = Vector2{-std::sin(angle) * side * Feather, std::cos(angle) * side * Feather};
        const auto radii = std::array{middle - core - Feather, middle - core, middle + core, middle + core + Feather};
        const auto colors = std::array{clear, shown, shown, clear};
        for (auto i = 0uz; i + 1 < std::size(radii); ++i) {
            const auto p = at(angle, radii[i]);
            const auto q = at(angle, radii[i + 1]);
            triangles.add(p, colors[i], q, colors[i + 1], add(q, tangent), clear);
            triangles.add(p, colors[i], add(q, tangent), clear, add(p, tangent), clear);
        }
    }
}

// The points of a rectangle with corners of the left and right radii
[[nodiscard]] inline auto roundedRectanglePoints(const Rectangle& rect, const float leftRadius, const float rightRadius)
    -> std::vector<Vector2>
{
    if (rect.width <= 0.f or rect.height <= 0.f) { return {}; }
    auto leftR = std::clamp(leftRadius, 0.f, rect.height * 0.5f);
    auto rightR = std::clamp(rightRadius, 0.f, rect.height * 0.5f);
    if (leftR + rightR > rect.width) {
        const auto scale = rect.width / (leftR + rightR);
        leftR *= scale;
        rightR *= scale;
    }
    if (leftR <= 0.f and rightR <= 0.f) {
        return {
            {rect.x, rect.y},
            {rect.x + rect.width, rect.y},
            {rect.x + rect.width, rect.y + rect.height},
            {rect.x, rect.y + rect.height}};
    }
    struct Corner {
        Vector2 center;
        float radius;
        float start;
    };
    const auto corners = std::array{
        Corner{{rect.x + rect.width - rightR, rect.y + rightR}, rightR, -0.5f}, // top right, from the top
        Corner{{rect.x + rect.width - rightR, rect.y + rect.height - rightR}, rightR, 0.f},
        Corner{{rect.x + leftR, rect.y + rect.height - leftR}, leftR, 0.5f},
        Corner{{rect.x + leftR, rect.y + leftR}, leftR, 1.f}};
    auto points = std::vector<Vector2>{};
    // Two corners that meet (a side of no length, as of a half round end) share a point: it goes in once, or the
    // outline gets an edge of no length there, which has no direction to draw its soft edge along.
    const auto isSame = [](const Vector2& a, const Vector2& b) {
        return std::abs(a.x - b.x) < 0.01f and std::abs(a.y - b.y) < 0.01f;
    };
    const auto addPoint = [&](const Vector2& point) {
        if (std::empty(points) or not isSame(points.back(), point)) { points.push_back(point); }
    };
    for (const auto& [center, r, start] : corners) {
        if (r <= 0.f) {
            addPoint(center);
            continue;
        }
        const auto perCorner = std::clamp(static_cast<int>(std::ceil(r * std::numbers::pi_v<float> * 0.25f)), 3, 64);
        for (auto i = 0; i <= perCorner; ++i) {
            const auto angle
                = std::numbers::pi_v<float> * (start + 0.5f * static_cast<float>(i) / static_cast<float>(perCorner));
            addPoint({center.x + std::cos(angle) * r, center.y + std::sin(angle) * r});
        }
    }
    if (std::size(points) > 1 and isSame(points.back(), points.front())) { points.pop_back(); }
    return points;
}

// The points of a rectangle with corners of the radius
[[nodiscard]] inline auto roundedRectanglePoints(const Rectangle& rect, const float radius) -> std::vector<Vector2>
{ return roundedRectanglePoints(rect, radius, radius); }

// The radius of the corners of raylib's rounded rectangles: `roundness` of half the shorter side
[[nodiscard]] inline auto cornerRadius(const Rectangle& rect, const float roundness) noexcept -> float
{ return std::min(rect.width, rect.height) * std::clamp(roundness, 0.f, 1.f) * 0.5f; }

// As `DrawRectangleRounded`
inline auto fillRoundedRectangle(const Rectangle& rect, const float roundness, const Color color) -> void
{
    if (rect.width <= 0.f or rect.height <= 0.f) { return; }
    fillConvexPolygon(roundedRectanglePoints(rect, cornerRadius(rect, roundness)), color);
}

// As `DrawRectangleRoundedLinesEx`: the border around the rectangle, outside of it
inline auto strokeRoundedRectangle(const Rectangle& rect, const float roundness, const float thick, const Color color)
    -> void
{
    if (rect.width <= 0.f or rect.height <= 0.f or thick <= 0.f) { return; }
    const auto half = thick * 0.5f;
    const auto radius = cornerRadius(rect, roundness);
    const auto path = Rectangle{rect.x - half, rect.y - half, rect.width + thick, rect.height + thick};
    strokeClosed(roundedRectanglePoints(path, radius > 0.f ? radius + half : 0.f), thick, color);
}

} // namespace pref::smooth
