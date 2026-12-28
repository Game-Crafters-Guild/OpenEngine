#include "BorderPaint.h"

#include "Mathematics/Interpolation.h"
#include "UI/ResolvedStyle.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace GameEngine
{

uint32_t BorderSideColor(const BorderColorsTRBL& colors, BoxSide side)
{
    switch (side)
    {
    case BoxSide::Top:
        return colors.Top;
    case BoxSide::Right:
        return colors.Right;
    case BoxSide::Bottom:
        return colors.Bottom;
    case BoxSide::Left:
    default:
        return colors.Left;
    }
}

float BorderSideWidth(const Box4& widths, BoxSide side)
{
    switch (side)
    {
    case BoxSide::Top:
        return widths.Top;
    case BoxSide::Right:
        return widths.Right;
    case BoxSide::Bottom:
        return widths.Bottom;
    case BoxSide::Left:
    default:
        return widths.Left;
    }
}

} // namespace GameEngine

namespace GameEngine::UI
{

namespace
{

constexpr uint32_t kAlphaMask = 0xFF000000u;
constexpr std::array<BoxSide, 4> kSides = {BoxSide::Top, BoxSide::Right, BoxSide::Bottom, BoxSide::Left};

// A corner of the box: the two sides that meet there, and the index of its
// radius in UIPrimitive::Radii (TL, TR, BR, BL).
struct BoxCorner
{
    BoxSide Horizontal;
    BoxSide Vertical;
    size_t Radius;
};

constexpr std::array<BoxCorner, 4> kCorners = {{
    {BoxSide::Top, BoxSide::Left, 0},
    {BoxSide::Top, BoxSide::Right, 1},
    {BoxSide::Bottom, BoxSide::Right, 2},
    {BoxSide::Bottom, BoxSide::Left, 3},
}};

float Width(const SolidBorderSides& border, BoxSide side)
{
    return BorderSideWidth(border.Widths, side);
}

uint32_t Color(const SolidBorderSides& border, BoxSide side)
{
    switch (side)
    {
    case BoxSide::Top:
        return border.Colors.Top;
    case BoxSide::Right:
        return border.Colors.Right;
    case BoxSide::Bottom:
        return border.Colors.Bottom;
    case BoxSide::Left:
    default:
        return border.Colors.Left;
    }
}

// ARGB and packed RGBA8 both hold the alpha in the top byte.
bool IsTransparent(uint32_t color)
{
    return (color & kAlphaMask) == 0u;
}

// Two sides paint two colors where they meet: both have a width, and the colors
// differ and are not transparent. A transparent side leaves the corner to the other.
bool JoinsTwoVisibleColors(float widthA, uint32_t colorA, float widthB, uint32_t colorB)
{
    return widthA > 0.0f && widthB > 0.0f && colorA != colorB && !IsTransparent(colorA) && !IsTransparent(colorB);
}

uint32_t RingColor(const SolidBorderSides& border)
{
    uint32_t ring = 0u;
    int ringSides = 0;
    for (BoxSide side : kSides)
    {
        if (Width(border, side) <= 0.0f)
            continue;
        int sides = 0;
        for (BoxSide other : kSides)
            sides += Width(border, other) > 0.0f && Color(border, other) == Color(border, side) ? 1 : 0;
        if (sides > ringSides)
        {
            ring = Color(border, side);
            ringSides = sides;
        }
    }
    return ring;
}

// The width of `side` in a band that paints only `painted`.
float BandWidth(const SolidBorderSides& border, BoxSide side, BoxSide painted)
{
    return side == painted ? Width(border, side) : 0.0f;
}

float RingWidth(const SolidBorderSides& border, uint32_t ring, BoxSide side)
{
    return Color(border, side) == ring ? Width(border, side) : 0.0f;
}

// The ring draws first, then the sides in other colors in TRBL order.
int DrawOrder(const SolidBorderSides& border, uint32_t ring, BoxSide side)
{
    return Color(border, side) == ring ? -1 : static_cast<int>(side);
}

// The half of the corner square next to the side `earlier`: the outer corner,
// the inner corner, and the point on the outer edge of `earlier` between them.
void AppendCornerTriangle(std::vector<UIPrimitive>& prims, const UIPrimitive& boxShape,
                          const SolidBorderSides& border, const BoxCorner& corner, BoxSide earlier)
{
    const bool left = corner.Vertical == BoxSide::Left;
    const bool top = corner.Horizontal == BoxSide::Top;
    const float outerX = left ? boxShape.X : boxShape.X + boxShape.W;
    const float outerY = top ? boxShape.Y : boxShape.Y + boxShape.H;
    const float innerX = left ? outerX + border.Widths.Left : outerX - border.Widths.Right;
    const float innerY = top ? outerY + border.Widths.Top : outerY - border.Widths.Bottom;
    const bool horizontalFirst = earlier == corner.Horizontal;
    UIPrimitive triangle = MakeTriangle(outerX, outerY, horizontalFirst ? innerX : outerX,
                                        horizontalFirst ? outerY : innerY, innerX, innerY,
                                        Color(border, earlier), 0.0f, GetClipIndex(boxShape.ModeAndFlags));
    SetOpacity(triangle, boxShape.Opacity);
    prims.push_back(triangle);
}

} // namespace

uint32_t AddBorderRing(UIPrimitive& box, const SolidBorderSides& border)
{
    const uint32_t ring = RingColor(border);
    AddBorderLTRB(box, RingWidth(border, ring, BoxSide::Left), RingWidth(border, ring, BoxSide::Top),
                  RingWidth(border, ring, BoxSide::Right), RingWidth(border, ring, BoxSide::Bottom), ring);
    return ring;
}

void AppendBorderSidesInOtherColors(std::vector<UIPrimitive>& prims, const UIPrimitive& boxShape,
                                    const SolidBorderSides& border, uint32_t ring, const JoinedBands* joined)
{
    for (BoxSide side : kSides)
    {
        if (Width(border, side) <= 0.0f || Color(border, side) == ring || IsTransparent(Color(border, side)))
            continue;
        UIPrimitive band = boxShape;
        band.FillColor = 0u;
        AddBorderLTRB(band, BandWidth(border, BoxSide::Left, side), BandWidth(border, BoxSide::Top, side),
                      BandWidth(border, BoxSide::Right, side), BandWidth(border, BoxSide::Bottom, side),
                      Color(border, side));
        // A band of a joined shape goes round the parts on its side, as the ring does.
        if (joined)
        {
            band.ModeAndFlags |= kPrimShapePartsBit;
            band.TextureIndex = joined->TextureIndex[static_cast<size_t>(side)];
            ExpandForEffects(band, joined->Reach);
        }
        prims.push_back(band);
    }

    for (const BoxCorner& corner : kCorners)
    {
        if (!JoinsTwoVisibleColors(Width(border, corner.Horizontal), Color(border, corner.Horizontal),
                                   Width(border, corner.Vertical), Color(border, corner.Vertical)))
            continue;
        // A rounded corner does not split: the later side paints over the earlier one.
        if (boxShape.Radii[corner.Radius] > 0.0f || boxShape.RadiiY[corner.Radius] > 0.0f)
            continue;
        const bool horizontalLater = DrawOrder(border, ring, corner.Horizontal) > DrawOrder(border, ring, corner.Vertical);
        AppendCornerTriangle(prims, boxShape, border, corner, horizontalLater ? corner.Vertical : corner.Horizontal);
    }
}

bool RoundedCornerJoinsTwoBorderColors(const Box4& widths, const BorderColorsTRBL& colors,
                                       const CornerRadiiTLTRBRBL& radii)
{
    const std::array<CornerRadius, 4> cornerRadii = {radii.TopLeft, radii.TopRight, radii.BottomRight,
                                                     radii.BottomLeft};
    for (const BoxCorner& corner : kCorners)
    {
        const CornerRadius& radius = cornerRadii[corner.Radius];
        if (radius.X <= 0.0f && radius.Y <= 0.0f)
            continue;
        if (JoinsTwoVisibleColors(BorderSideWidth(widths, corner.Horizontal), BorderSideColor(colors, corner.Horizontal),
                                  BorderSideWidth(widths, corner.Vertical), BorderSideColor(colors, corner.Vertical)))
            return true;
    }
    return false;
}

namespace
{

// Upper bound on the dots/dashes one element's decorative border may emit.
// A dashed/dotted stroke scales its segment count with the element perimeter,
// so a large element could otherwise flood the primitive buffer. Realistic
// full-window borders stay well under this; past it the stroke is decorative
// enough that a truncated tail is imperceptible.
constexpr int kMaxBorderDecorationPrimitives = 4096;

// Physical px: a path step, a segment or a dash chunk shorter than this is none.
constexpr float kMinPathLengthPx = 0.001f;

// A part of a dash shorter than this fraction of the dash is none.
constexpr float kMinDashFraction = 0.001f;

// The dots of one dotted border, as EmitDottedBorder places them.
struct BorderDots
{
    std::vector<UI::UIPrimitive>& Out;
    const BorderColorsTRBL& Colors;
    std::span<const UI::BorderGap> Gaps;
    float Size = 0.0f;
    uint16_t ClipIndex = UI::kNoClip;
    float Opacity = 1.0f;
    int Emitted = 0;
};

// Appends the round dot of `side` at (x, y) in that side's color: none past the primitive cap, none on a gap.
void AppendBorderDot(BorderDots& dots, float x, float y, BoxSide side)
{
    const float along = side == BoxSide::Top || side == BoxSide::Bottom ? x : y;
    const bool onAGap = std::any_of(dots.Gaps.begin(), dots.Gaps.end(), [side, along, &dots](const UI::BorderGap& gap) {
        return gap.Overlaps(side, along, along + dots.Size);
    });
    if (dots.Emitted >= kMaxBorderDecorationPrimitives || onAGap)
        return;
    ++dots.Emitted;
    const float radius = dots.Size * 0.5f;
    UI::UIPrimitive dot = UI::MakeRect(x, y, dots.Size, dots.Size, UI::PackFromARGB(BorderSideColor(dots.Colors, side)),
                                       radius, radius, radius, radius);
    UI::SetClip(dot, dots.ClipIndex);
    UI::SetOpacity(dot, dots.Opacity);
    dots.Out.push_back(dot);
}

} // namespace

// `border-style: dotted`: round dots on the straight part of each edge, in the side's color and the widest edge's
// size, none in `gaps` (where a joined part meets the box). x, y, w, h: the element rect in physical px; cs
// converts CSS widths and radii to physical px.
void EmitDottedBorder(std::vector<UI::UIPrimitive>& outPrims, const ResolvedStyle& style,
                      const CornerRadiiTLTRBRBL& usedRadii,
                      float x, float y, float w, float h, float cs,
                      uint16_t clipIdx, float opacity, std::span<const UI::BorderGap> gaps)
{
    const Box4& bw = style.Layout.BorderWidth;
    const float borderWidth = std::max({bw.Top, bw.Right, bw.Bottom, bw.Left}) * cs;
    const float dotSize = std::max(2.0f * cs, borderWidth * 2.0f);
    const float pitch = dotSize * 3.0f;
    // A non-positive pitch (degenerate content scale) would spin the edge
    // loops forever without ever advancing.
    if (pitch <= 0.0f)
        return;
    const float radius = std::max({usedRadii.TopLeft.X, usedRadii.TopLeft.Y,
                                   usedRadii.TopRight.X, usedRadii.TopRight.Y,
                                   usedRadii.BottomRight.X, usedRadii.BottomRight.Y,
                                   usedRadii.BottomLeft.X, usedRadii.BottomLeft.Y}) * cs;
    const float cornerInset = std::max(dotSize * 0.5f, radius * 0.55f);

    BorderDots dots{outPrims, style.Visual.BorderColor, gaps, dotSize, clipIdx, opacity};

    const float left = x + borderWidth * 0.5f - dotSize * 0.5f;
    const float right = x + w - borderWidth * 0.5f - dotSize * 0.5f;
    const float top = y + borderWidth * 0.5f - dotSize * 0.5f;
    const float bottom = y + h - borderWidth * 0.5f - dotSize * 0.5f;
    for (float dotX = x + cornerInset; dotX <= x + w - cornerInset - dotSize; dotX += pitch)
    {
        if (dots.Emitted >= kMaxBorderDecorationPrimitives)
            break;
        if (bw.Top > 0.0f) AppendBorderDot(dots, dotX, top, BoxSide::Top);
        if (bw.Bottom > 0.0f) AppendBorderDot(dots, dotX, bottom, BoxSide::Bottom);
    }
    for (float dotY = y + cornerInset; dotY <= y + h - cornerInset - dotSize; dotY += pitch)
    {
        if (dots.Emitted >= kMaxBorderDecorationPrimitives)
            break;
        if (bw.Left > 0.0f) AppendBorderDot(dots, left, dotY, BoxSide::Left);
        if (bw.Right > 0.0f) AppendBorderDot(dots, right, dotY, BoxSide::Right);
    }
}

namespace
{

// Appends the part of the line from (x0, y0) to (x1, y1) between the fractions `from` and `to` of its length.
void AppendDash(std::vector<UI::UIPrimitive>& outPrims, float x0, float y0, float x1, float y1, float from, float to,
               float width, uint32_t color, uint16_t clipIdx, float opacity)
{
    UI::UIPrimitive dash = UI::MakeLine(Math::Lerp(x0, x1, from), Math::Lerp(y0, y1, from), Math::Lerp(x0, x1, to),
                                        Math::Lerp(y0, y1, to), width, color, clipIdx);
    UI::SetOpacity(dash, opacity);
    outPrims.push_back(dash);
}

// Appends the part of the dash from (x0, y0) to (x1, y1) on `side` between the fractions `from` and
// `to` of its length, less its parts in `gaps`. Returns how many line primitives it appended.
int AppendDashOutsideGaps(std::vector<UI::UIPrimitive>& outPrims, float x0, float y0, float x1, float y1, float from,
                          float to, BoxSide side, std::span<const UI::BorderGap> gaps, float width, uint32_t color,
                          uint16_t clipIdx, float opacity)
{
    if (to - from <= kMinDashFraction)
        return 0;
    if (gaps.empty())
    {
        AppendDash(outPrims, x0, y0, x1, y1, from, to, width, color, clipIdx, opacity);
        return 1;
    }
    const UI::BorderGap& gap = gaps.front();
    const bool alongX = side == BoxSide::Top || side == BoxSide::Bottom;
    const float along0 = alongX ? x0 : y0;
    const float along1 = alongX ? x1 : y1;
    const float pieceStart = Math::Lerp(along0, along1, from);
    const float pieceEnd = Math::Lerp(along0, along1, to);
    // A line's round cap reaches half its width past each end.
    const float cap = width * 0.5f;
    if (!gap.Overlaps(side, std::min(pieceStart, pieceEnd) - cap, std::max(pieceStart, pieceEnd) + cap))
        return AppendDashOutsideGaps(outPrims, x0, y0, x1, y1, from, to, side, gaps.subspan(1), width, color, clipIdx,
                                     opacity);
    if (std::abs(along1 - along0) <= kMinPathLengthPx)
        return 0;
    // The piece keeps [from, beforeGap] and [afterGap, to], as fractions of the dash from (x0, y0).
    const float atStart = (gap.Start - cap - along0) / (along1 - along0);
    const float atEnd = (gap.End + cap - along0) / (along1 - along0);
    const float beforeGap = std::clamp(std::min(atStart, atEnd), from, to);
    const float afterGap = std::clamp(std::max(atStart, atEnd), from, to);
    return AppendDashOutsideGaps(outPrims, x0, y0, x1, y1, from, beforeGap, side, gaps.subspan(1), width, color,
                                 clipIdx, opacity) +
           AppendDashOutsideGaps(outPrims, x0, y0, x1, y1, afterGap, to, side, gaps.subspan(1), width, color, clipIdx,
                                 opacity);
}


// A point of a dashed border's path. Side is the side of the path segment that ends at the point.
struct BorderPathPoint
{
    float X;
    float Y;
    BoxSide Side;
};

// The corner radius of the stroke's center line: the used radius in physical px pulled in by half the
// border, per axis, and clamped to half the path's width and height so opposite corners cannot cross.
CornerRadius StrokeRadius(const CornerRadius& used, float cs, float halfBorder, float maxRadiusX, float maxRadiusY)
{
    return CornerRadius{std::min(maxRadiusX, std::max(0.0f, used.X * cs - halfBorder)),
                        std::min(maxRadiusY, std::max(0.0f, used.Y * cs - halfBorder))};
}

// Appends the point unless it is the path's last point.
void AppendPathPoint(std::vector<BorderPathPoint>& path, float pointX, float pointY, BoxSide side)
{
    if (path.empty() || std::abs(path.back().X - pointX) > kMinPathLengthPx ||
        std::abs(path.back().Y - pointY) > kMinPathLengthPx)
    {
        path.push_back({pointX, pointY, side});
    }
}

// Appends an elliptical corner arc: x rides cos against the horizontal semi-axis, y rides sin against the
// vertical one. A corner with either axis zero is square (css-backgrounds-3 §5) and gives only its end point.
// The steps are short against half a dash, so a dash follows the curve.
void AppendPathArc(std::vector<BorderPathPoint>& path, float centerX, float centerY, const CornerRadius& radius,
                   float startAngle, float endAngle, BoxSide sideBefore, BoxSide sideAfter, float dashLength)
{
    if (radius.X <= 0.0f || radius.Y <= 0.0f)
    {
        AppendPathPoint(path, centerX + std::cos(endAngle) * radius.X, centerY + std::sin(endAngle) * radius.Y,
                        sideAfter);
        return;
    }

    const float maxAxis = std::max(radius.X, radius.Y);
    const int steps = std::max(
        4, static_cast<int>(std::ceil(std::abs(endAngle - startAngle) * maxAxis / std::max(1.0f, dashLength * 0.5f))));
    for (int step = 1; step <= steps; ++step)
    {
        const float t = static_cast<float>(step) / static_cast<float>(steps);
        const float angle = Math::Lerp(startAngle, endAngle, t);
        AppendPathPoint(path, centerX + std::cos(angle) * radius.X, centerY + std::sin(angle) * radius.Y,
                        step * 2 <= steps ? sideBefore : sideAfter);
    }
}

} // namespace

// `border-style: dashed`: one dash pattern along the whole rounded perimeter, so it stays continuous through the
// corners; a dash takes its side's color and the widest edge's width, and none crosses `gaps` (where a joined part
// meets the box). x, y, w, h: the element rect in physical px; cs converts CSS widths and radii to physical px.
void EmitDashedBorder(std::vector<UI::UIPrimitive>& outPrims, const ResolvedStyle& style,
                      const CornerRadiiTLTRBRBL& usedRadii,
                      float x, float y, float w, float h, float cs,
                      uint16_t clipIdx, float opacity, std::span<const UI::BorderGap> gaps)
{
    const Box4& bw = style.Layout.BorderWidth;
    const float borderWidth = std::max({bw.Top, bw.Right, bw.Bottom, bw.Left}) * cs;
    const float dashLength = std::max(6.0f * cs, borderWidth * 4.0f);
    const float gapLength = std::max(4.0f * cs, borderWidth * 3.0f);
    // Without a positive dash+gap (degenerate content scale) the pattern walk
    // can't advance and would loop forever.
    if (dashLength <= 0.0f || gapLength <= 0.0f)
        return;
    const float halfBorder = borderWidth * 0.5f;
    const float left = x + halfBorder;
    const float right = x + w - halfBorder;
    const float top = y + halfBorder;
    const float bottom = y + h - halfBorder;
    const float maxRadiusX = std::max(0.0f, (right - left) * 0.5f);
    const float maxRadiusY = std::max(0.0f, (bottom - top) * 0.5f);
    const CornerRadius radiusTL = StrokeRadius(usedRadii.TopLeft, cs, halfBorder, maxRadiusX, maxRadiusY);
    const CornerRadius radiusTR = StrokeRadius(usedRadii.TopRight, cs, halfBorder, maxRadiusX, maxRadiusY);
    const CornerRadius radiusBR = StrokeRadius(usedRadii.BottomRight, cs, halfBorder, maxRadiusX, maxRadiusY);
    const CornerRadius radiusBL = StrokeRadius(usedRadii.BottomLeft, cs, halfBorder, maxRadiusX, maxRadiusY);
    constexpr float kPi = std::numbers::pi_v<float>;

    std::vector<BorderPathPoint> path;
    path.reserve(48);
    AppendPathPoint(path, left + radiusTL.X, top, BoxSide::Top);
    AppendPathPoint(path, right - radiusTR.X, top, BoxSide::Top);
    AppendPathArc(path, right - radiusTR.X, top + radiusTR.Y, radiusTR, -kPi * 0.5f, 0.0f, BoxSide::Top, BoxSide::Right,
                  dashLength);
    AppendPathPoint(path, right, bottom - radiusBR.Y, BoxSide::Right);
    AppendPathArc(path, right - radiusBR.X, bottom - radiusBR.Y, radiusBR, 0.0f, kPi * 0.5f, BoxSide::Right,
                  BoxSide::Bottom, dashLength);
    AppendPathPoint(path, left + radiusBL.X, bottom, BoxSide::Bottom);
    AppendPathArc(path, left + radiusBL.X, bottom - radiusBL.Y, radiusBL, kPi * 0.5f, kPi, BoxSide::Bottom,
                  BoxSide::Left, dashLength);
    AppendPathPoint(path, left, top + radiusTL.Y, BoxSide::Left);
    AppendPathArc(path, left + radiusTL.X, top + radiusTL.Y, radiusTL, kPi, kPi * 1.5f, BoxSide::Left, BoxSide::Top,
                  dashLength);

    bool drawing = true;
    float patternRemaining = dashLength;
    int emitted = 0;
    for (size_t pointIndex = 1; pointIndex < path.size(); ++pointIndex)
    {
        const BorderPathPoint& start = path[pointIndex - 1];
        const BorderPathPoint& end = path[pointIndex];
        const float dx = end.X - start.X;
        const float dy = end.Y - start.Y;
        const float segmentLength = std::sqrt(dx * dx + dy * dy);
        if (segmentLength <= kMinPathLengthPx)
            continue;

        const bool sidePaints = BorderSideWidth(bw, end.Side) > 0.0f;
        const uint32_t packedColor = UI::PackFromARGB(BorderSideColor(style.Visual.BorderColor, end.Side));
        float segmentOffset = 0.0f;
        while (segmentOffset < segmentLength - kMinPathLengthPx)
        {
            const float chunkLength = std::min(patternRemaining, segmentLength - segmentOffset);
            if (drawing && sidePaints && chunkLength > kMinPathLengthPx)
            {
                const float startT = segmentOffset / segmentLength;
                const float endT = (segmentOffset + chunkLength) / segmentLength;
                emitted += AppendDashOutsideGaps(outPrims, start.X + dx * startT, start.Y + dy * startT,
                                                start.X + dx * endT, start.Y + dy * endT, 0.0f, 1.0f, end.Side, gaps,
                                                borderWidth, packedColor, clipIdx, opacity);
                if (emitted >= kMaxBorderDecorationPrimitives)
                    return;
            }

            segmentOffset += chunkLength;
            patternRemaining -= chunkLength;
            if (patternRemaining <= kMinPathLengthPx)
            {
                drawing = !drawing;
                patternRemaining = drawing ? dashLength : gapLength;
            }
        }
    }
}

} // namespace GameEngine::UI
