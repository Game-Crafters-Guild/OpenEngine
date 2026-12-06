#pragma once

#include "Mathematics/RectInt.h"

#include <algorithm>
#include <cstdint>

namespace GameEngine
{
namespace Mathematics
{

/// Axis-aligned rectangle. Coordinates are in the caller's space
/// (UI, graph, screen — the type does not pick one).
struct Rect
{
    float X = 0.0f;
    float Y = 0.0f;
    float Width = 0.0f;
    float Height = 0.0f;

    bool operator==(const Rect&) const = default;

    float Right() const { return X + Width; }
    float Bottom() const { return Y + Height; }

    /// For callers that think in edges rather than origin and size.
    static Rect FromEdges(float left, float top, float right, float bottom)
    {
        return Rect{left, top, right - left, bottom - top};
    }

    /// True when interiors intersect. Edges that only touch do not overlap.
    bool Overlaps(const Rect& other) const
    {
        return X < other.Right() && Right() > other.X &&
               Y < other.Bottom() && Bottom() > other.Y;
    }

    /// True when the rect has no area: a width or height of zero, negative or NaN.
    bool IsEmpty() const { return !(Width > 0.0f && Height > 0.0f); }

    /// The area both rects cover. Empty (IsEmpty) when they do not overlap.
    Rect Intersection(const Rect& other) const
    {
        return FromEdges(std::max(X, other.X), std::max(Y, other.Y),
                         std::min(Right(), other.Right()), std::min(Bottom(), other.Bottom()));
    }

    /// The smallest rect that holds both. An empty (IsEmpty) rect adds nothing, so a bound that starts
    /// as Rect{} takes the first rect it unites with. Two empty rects give an empty rect.
    /// Both rects must have a finite X and Y: a rect with a NaN origin is not empty, and the result then depends on the order.
    Rect Union(const Rect& other) const
    {
        if (other.IsEmpty())
            return *this;
        if (IsEmpty())
            return other;
        return FromEdges(std::min(X, other.X), std::min(Y, other.Y),
                         std::max(Right(), other.Right()), std::max(Bottom(), other.Bottom()));
    }

    /// Grow (or shrink, if margin is negative) equally on every side.
    Rect Inflated(float margin) const
    {
        return Rect{X - margin, Y - margin, Width + 2.0f * margin, Height + 2.0f * margin};
    }

    /// The cells of a grid of `side` x `side` cells over [0,1]^2 that the rect touches. Each edge lies in cell
    /// floor(edge * side) clamped to the grid, so a high edge on a cell border touches the cell past it and a
    /// zero-area rect touches the cell under it. Empty when an edge is inverted or NaN.
    RectInt UnitGridCells(uint32_t side) const
    {
        if (!(Right() >= X && Bottom() >= Y))
            return RectInt{};
        const float scale = static_cast<float>(side);
        const float last = static_cast<float>(side - 1u);
        const int32_t x0 = static_cast<int32_t>(std::clamp(X * scale, 0.0f, last));
        const int32_t y0 = static_cast<int32_t>(std::clamp(Y * scale, 0.0f, last));
        const int32_t x1 = static_cast<int32_t>(std::clamp(Right() * scale, 0.0f, last));
        const int32_t y1 = static_cast<int32_t>(std::clamp(Bottom() * scale, 0.0f, last));
        return RectInt{x0, y0, x1 - x0 + 1, y1 - y0 + 1};
    }
};

} // namespace Mathematics
} // namespace GameEngine

