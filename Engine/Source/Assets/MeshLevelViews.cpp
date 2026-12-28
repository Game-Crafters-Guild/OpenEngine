#include "MeshLevelViews.h"

#include "Assets/ModelAsset.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/RectInt.h"
#include "Mathematics/Vector2.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace GameEngine {

namespace {

constexpr size_t kViewCellCount = static_cast<size_t>(kLevelViewCells) * kLevelViewCells;

// The axes of one view, in mesh space.
struct LevelViewBasis {
    Mathematics::Vector3 Across;
    Mathematics::Vector3 Down;
    Mathematics::Vector3 Direction;
};

LevelViewBasis MakeLevelViewBasis(size_t axis) {
    static constexpr std::array<Mathematics::Vector3, kLevelViewAxisCount> kDirections = {{
        {1, 0, 0}, {0, 1, 0}, {0, 0, 1},  {1, 1, 0},  {1, -1, 0}, {0, 1, 1},  {0, 1, -1},
        {1, 0, 1}, {1, 0, -1}, {1, 1, 1}, {-1, 1, 1}, {1, 1, -1}, {-1, 1, -1}}};
    LevelViewBasis basis;
    basis.Direction = kDirections[axis].NormalizeOrZero();
    const Mathematics::Vector3 up = std::abs(basis.Direction.y) < 0.9f ? Mathematics::Vector3(0.0f, 1.0f, 0.0f)
                                                                       : Mathematics::Vector3(1.0f, 0.0f, 0.0f);
    basis.Across = Mathematics::Vector3::Cross(up, basis.Direction).NormalizeOrZero();
    basis.Down = Mathematics::Vector3::Cross(basis.Direction, basis.Across);
    return basis;
}

// The corners of the triangle at `first` in a view: x and y in cells, z the depth along the view direction in cells.
std::array<Mathematics::Vector3, 3> ViewCorners(std::span<const Vertex> vertices, std::span<const uint32> indices,
                                                size_t first, const LevelViewFrame& frame,
                                                const LevelViewBasis& basis) {
    constexpr float kCenter = 0.5f * static_cast<float>(kLevelViewCells);
    std::array<Mathematics::Vector3, 3> corners;
    for (size_t corner = 0; corner < 3; ++corner) {
        const Vertex& vertex = vertices[indices[first + corner]];
        const Mathematics::Vector3 offset =
            Mathematics::Vector3(vertex.Position[0], vertex.Position[1], vertex.Position[2]) - frame.Center;
        corners[corner] = {Mathematics::Vector3::Dot(offset, basis.Across) * frame.CellsPerUnit + kCenter,
                           Mathematics::Vector3::Dot(offset, basis.Down) * frame.CellsPerUnit + kCenter,
                           Mathematics::Vector3::Dot(offset, basis.Direction) * frame.CellsPerUnit};
    }
    return corners;
}

// Calls `span(row, firstColumn, lastColumn)` for each row of cells whose centers a triangle covers, its edges included.
// `corners` are in cells. A triangle with no area covers no cell.
template <typename SpanFunction>
void ForEachCoveredSpan(std::array<Mathematics::Vector2, 3> corners, const SpanFunction& span) {
    const float doubledArea = Mathematics::PolygonDoubledSignedArea(corners);
    if (doubledArea == 0.0f)
        return;
    if (doubledArea < 0.0f)
        std::swap(corners[1], corners[2]);
    const auto [lowY, highY] = std::minmax({corners[0].y, corners[1].y, corners[2].y});
    const int32 firstRow = std::max<int32>(static_cast<int32>(std::ceil(lowY - 0.5f)), 0);
    const int32 lastRow = std::min<int32>(static_cast<int32>(std::floor(highY - 0.5f)), kLevelViewCells - 1);
    for (int32 row = firstRow; row <= lastRow; ++row) {
        // Each edge (a, b) keeps the points p with (b - a) x (p - a) >= 0, a
        // bound on x along the row's center line.
        const float centerY = static_cast<float>(row) + 0.5f;
        float spanLow = 0.0f;
        float spanHigh = static_cast<float>(kLevelViewCells);
        for (size_t edge = 0; edge < 3; ++edge) {
            const Mathematics::Vector2& a = corners[edge];
            const Mathematics::Vector2& b = corners[(edge + 1) % 3];
            const float slope = a.y - b.y;
            const float offset = (b.x - a.x) * (centerY - a.y) - slope * a.x;
            if (slope > 0.0f)
                spanLow = std::max(spanLow, -offset / slope);
            else if (slope < 0.0f)
                spanHigh = std::min(spanHigh, -offset / slope);
            else if (offset < 0.0f)
                spanHigh = -1.0f;
        }
        const int32 firstColumn = std::max<int32>(static_cast<int32>(std::ceil(spanLow - 0.5f)), 0);
        const int32 lastColumn =
            std::min<int32>(static_cast<int32>(std::floor(spanHigh - 0.5f)), kLevelViewCells - 1);
        if (firstColumn <= lastColumn)
            span(row, firstColumn, lastColumn);
    }
}

// Depth of a cell that draws nothing.
constexpr float kNoDepth = -std::numeric_limits<float>::infinity();
// Part of a cell that draws nothing, or of a surface that does not know its parts.
constexpr uint32 kNoPart = 0xFFFFFFFFu;

// Grows the cells `bounds` to hold a span of one row, both ends included.
void GrowToHoldSpan(Mathematics::RectInt& bounds, int32 row, int32 firstColumn, int32 lastColumn) {
    if (bounds.Width == 0) {
        bounds = {firstColumn, row, lastColumn - firstColumn + 1, 1};
        return;
    }
    const int32 right = std::max(bounds.Right(), lastColumn + 1);
    const int32 bottom = std::max(bounds.Bottom(), row + 1);
    bounds.X = std::min(bounds.X, firstColumn);
    bounds.Y = std::min(bounds.Y, row);
    bounds.Width = right - bounds.X;
    bounds.Height = bottom - bounds.Y;
}

// What a level draws in each cell of one view.
struct LevelView {
    Vector<float> Depth; // towards the eye, in cells
    Vector<uint32> Part;
    Mathematics::RectInt Drawn; // the cells that hold every drawn one

    void Clear() {
        Depth.assign(kViewCellCount, kNoDepth);
        Part.assign(kViewCellCount, kNoPart);
        Drawn = {};
    }
};

// The plane of a face in view cells. The clamp to its corners' depths holds the depth of a steep one.
struct FacePlane {
    Mathematics::Vector3 Corner;
    float DepthPerColumn = 0.0f;
    float DepthPerRow = 0.0f;
    float LowDepth = 0.0f;
    float HighDepth = 0.0f;
    float Side = 1.0f; // of the axis that the view looks from
    uint32 Part = kNoPart;
};

void DrawFaceSpan(const FacePlane& face, int32 row, int32 firstColumn, int32 lastColumn, LevelView& view) {
    GrowToHoldSpan(view.Drawn, row, firstColumn, lastColumn);
    const float rowDepth = face.Corner.z + (static_cast<float>(row) + 0.5f - face.Corner.y) * face.DepthPerRow;
    const size_t rowStart = static_cast<size_t>(row) * kLevelViewCells;
    for (int32 column = firstColumn; column <= lastColumn; ++column) {
        const float plane = rowDepth + (static_cast<float>(column) + 0.5f - face.Corner.x) * face.DepthPerColumn;
        const float depth = face.Side * std::clamp(plane, face.LowDepth, face.HighDepth);
        const size_t cell = rowStart + static_cast<size_t>(column);
        if (depth <= view.Depth[cell])
            continue;
        view.Depth[cell] = depth;
        view.Part[cell] = face.Part;
    }
}

// The front faces of a level, seen from both ends of one axis: [0] from its positive end, [1] from its negative end.
void DrawLevelViews(const LevelSurface& surface, const LevelViewFrame& frame, const LevelViewBasis& basis,
                    std::array<LevelView, 2>& views) {
    for (LevelView& view : views)
        view.Clear();
    for (size_t first = 0; first + 2 < surface.Indices.size(); first += 3) {
        const std::array<Mathematics::Vector3, 3> corners =
            ViewCorners(surface.Vertices, surface.Indices, first, frame, basis);
        // The view axes keep the orientation of mesh space, so the winding tells which end of the axis sees the face.
        const Mathematics::Vector3 normal =
            Mathematics::Vector3::Cross(corners[1] - corners[0], corners[2] - corners[0]);
        if (normal.z == 0.0f)
            continue;
        FacePlane face;
        face.Corner = corners[0];
        face.DepthPerColumn = -normal.x / normal.z;
        face.DepthPerRow = -normal.y / normal.z;
        face.LowDepth = std::min({corners[0].z, corners[1].z, corners[2].z});
        face.HighDepth = std::max({corners[0].z, corners[1].z, corners[2].z});
        face.Side = normal.z > 0.0f ? 1.0f : -1.0f;
        if (!surface.PartOfVertex.empty())
            face.Part = surface.PartOfVertex[surface.Indices[first]];
        LevelView& view = views[normal.z > 0.0f ? 0 : 1];
        ForEachCoveredSpan({Mathematics::Vector2(corners[0].x, corners[0].y),
                            Mathematics::Vector2(corners[1].x, corners[1].y),
                            Mathematics::Vector2(corners[2].x, corners[2].y)},
                           [&](int32 row, int32 firstColumn, int32 lastColumn) {
                               DrawFaceSpan(face, row, firstColumn, lastColumn, view);
                           });
    }
}

// Sums over the cells of a rectangle of a view: the count of set cells in any square of it.
class CellSums {
public:
    // Counts the cells inside `bounds` for which `isSet(cell)` holds.
    template <typename Predicate>
    void Build(const Mathematics::RectInt& bounds, const Predicate& isSet) {
        m_Bounds = bounds;
        m_Stride = bounds.Width + 1;
        m_Sums.assign(static_cast<size_t>(m_Stride) * static_cast<size_t>(bounds.Height + 1), 0u);
        for (int32 row = bounds.Y; row < bounds.Bottom(); ++row) {
            const uint32* above = &m_Sums[static_cast<size_t>(row - bounds.Y) * static_cast<size_t>(m_Stride)];
            uint32* sums = &m_Sums[static_cast<size_t>(row - bounds.Y + 1) * static_cast<size_t>(m_Stride)];
            uint32 rowSum = 0;
            for (int32 column = bounds.X; column < bounds.Right(); ++column) {
                rowSum += isSet(static_cast<size_t>(row) * kLevelViewCells + static_cast<size_t>(column)) ? 1u : 0u;
                sums[column - bounds.X + 1] = above[column - bounds.X + 1] + rowSum;
            }
        }
    }

    // The set cells of the square of `width` cells whose lowest cell is (column, row). No cell outside the bounds is set.
    uint32 InSquare(int32 column, int32 row, int32 width) const {
        const int32 left = std::clamp(column, m_Bounds.X, m_Bounds.Right()) - m_Bounds.X;
        const int32 right = std::clamp(column + width, m_Bounds.X, m_Bounds.Right()) - m_Bounds.X;
        const int32 top = std::clamp(row, m_Bounds.Y, m_Bounds.Bottom()) - m_Bounds.Y;
        const int32 bottom = std::clamp(row + width, m_Bounds.Y, m_Bounds.Bottom()) - m_Bounds.Y;
        return At(right, bottom) + At(left, top) - At(left, bottom) - At(right, top);
    }

private:
    uint32 At(int32 column, int32 row) const {
        return m_Sums[static_cast<size_t>(row) * static_cast<size_t>(m_Stride) + static_cast<size_t>(column)];
    }

    Mathematics::RectInt m_Bounds;
    int32 m_Stride = 1;
    Vector<uint32> m_Sums;
};

// Finds the widest patch that one view of a level misses. The storage serves every view.
class MissingPatchSearch {
public:
    // Widens `width` to the widest missing patch of this view, in cells.
    void Widen(const LevelView& lod0, const LevelView& level, bool knowsParts, int32& width) {
        const Mathematics::RectInt& bounds = lod0.Drawn;
        if (bounds.Width == 0)
            return;
        // How far the level draws behind LOD0: infinitely far where it draws nothing, 0 where LOD0 draws nothing.
        m_Behind.assign(kViewCellCount, 0.0f);
        for (int32 row = bounds.Y; row < bounds.Bottom(); ++row)
            for (int32 column = bounds.X; column < bounds.Right(); ++column) {
                const size_t cell = static_cast<size_t>(row) * kLevelViewCells + static_cast<size_t>(column);
                if (lod0.Depth[cell] != kNoDepth)
                    m_Behind[cell] = lod0.Depth[cell] - level.Depth[cell];
            }
        // Steps up while a wider patch is missing, then halves the step.
        for (int32 step = 1; step > 0;) {
            if (width + step <= kLevelViewCells && Misses(lod0, level, width + step)) {
                width += step;
                step *= 2;
            } else {
                step /= 2;
            }
        }
        if (knowsParts)
            WidenReplaced(lod0, level, width);
    }

private:
    // Whether some square of `width` cells about a gone cell is missing (MeasureMissingPatches): a quarter of its cells
    // are gone, and the level draws nothing in it. At kMissingPatchErrorScale a square is 5 pixels wide where its level
    // starts, so a piece under a quarter of that is about one pixel wide and shows little.
    bool Misses(const LevelView& lod0, const LevelView& level, int32 width) {
        const auto isGone = [this, behind = static_cast<float>(width)](size_t cell) { return m_Behind[cell] >= behind; };
        const Mathematics::RectInt& bounds = lod0.Drawn;
        m_Gone.Build(bounds, isGone);
        const uint32 squareCells = static_cast<uint32>(width * width);
        if (4u * m_Gone.InSquare(0, 0, kLevelViewCells) < squareCells)
            return false;
        m_Kept.Build(level.Drawn, [&](size_t cell) { return level.Depth[cell] != kNoDepth && !isGone(cell); });
        const int32 half = width / 2;
        for (int32 row = bounds.Y; row < bounds.Bottom(); ++row) {
            for (int32 column = bounds.X; column < bounds.Right(); ++column) {
                if (isGone(static_cast<size_t>(row) * kLevelViewCells + static_cast<size_t>(column)) &&
                    4u * m_Gone.InSquare(column - half, row - half, width) >= squareCells &&
                    m_Kept.InSquare(column - half, row - half, width) == 0u)
                    return true;
            }
        }
        return false;
    }

    // Widens `width` to the widest square that LOD0 fills with one part and in which the level draws none of that part.
    void WidenReplaced(const LevelView& lod0, const LevelView& level, int32& width) {
        m_Squares.assign(kViewCellCount, 0);
        for (int32 row = lod0.Drawn.Y; row < lod0.Drawn.Bottom(); ++row) {
            for (int32 column = lod0.Drawn.X; column < lod0.Drawn.Right(); ++column) {
                const size_t cell = static_cast<size_t>(row) * kLevelViewCells + static_cast<size_t>(column);
                const uint32 part = lod0.Part[cell];
                if (part == kNoPart || level.Part[cell] == part)
                    continue;
                int32 square = 0;
                if (row > 0 && column > 0) {
                    const size_t left = cell - 1u;
                    const size_t above = cell - kLevelViewCells;
                    if (lod0.Part[left] == part && lod0.Part[above] == part && lod0.Part[above - 1u] == part)
                        square = std::min({m_Squares[left], m_Squares[above], m_Squares[above - 1u]});
                }
                m_Squares[cell] = square + 1;
                width = std::max(width, square + 1);
            }
        }
    }

    Vector<float> m_Behind;
    CellSums m_Gone;
    CellSums m_Kept;
    // Per cell, the side of the widest replaced square whose highest cell it is.
    Vector<int32> m_Squares;
};

} // namespace

LevelViewFrame MakeLevelViewFrame(const Mathematics::Vector3& low, const Mathematics::Vector3& high) {
    LevelViewFrame frame;
    frame.Center = (low + high) * 0.5f;
    frame.CellsPerUnit = static_cast<float>(kLevelViewCells) / std::max((high - low).Length(), 1e-9f);
    return frame;
}

LevelCoverage RasterizeCoverage(std::span<const Vertex> vertices, std::span<const uint32> indices,
                                const LevelViewFrame& frame) {
    LevelCoverage counts{};
    Vector<uint8> cells;
    const auto coverSpan = [&cells](int32 row, int32 firstColumn, int32 lastColumn) {
        const auto rowStart = cells.begin() + static_cast<std::ptrdiff_t>(row) * kLevelViewCells;
        std::fill(rowStart + firstColumn, rowStart + lastColumn + 1, uint8{1});
    };
    for (size_t axis = 0; axis < kLevelViewAxisCount; ++axis) {
        const LevelViewBasis basis = MakeLevelViewBasis(axis);
        cells.assign(kViewCellCount, 0u);
        for (size_t first = 0; first + 2 < indices.size(); first += 3) {
            const std::array<Mathematics::Vector3, 3> corners = ViewCorners(vertices, indices, first, frame, basis);
            ForEachCoveredSpan({Mathematics::Vector2(corners[0].x, corners[0].y),
                                Mathematics::Vector2(corners[1].x, corners[1].y),
                                Mathematics::Vector2(corners[2].x, corners[2].y)},
                               coverSpan);
        }
        for (const uint8 cell : cells)
            counts[axis] += cell;
    }
    return counts;
}

float CoverageRatio(const LevelCoverage& level, const LevelCoverage& lod0) {
    uint64 levelCells = 0;
    uint64 lod0Cells = 0;
    for (size_t axis = 0; axis < kLevelViewAxisCount; ++axis) {
        levelCells += level[axis];
        lod0Cells += lod0[axis];
    }
    return static_cast<float>(static_cast<double>(levelCells) / static_cast<double>(std::max<uint64>(lod0Cells, 1u)));
}

Vector<float> MeasureMissingPatches(const LevelSurface& lod0, std::span<const LevelSurface> levels,
                                    const LevelViewFrame& frame) {
    Vector<int32> widths(levels.size(), 0);
    std::array<LevelView, 2> lod0Views;
    std::array<LevelView, 2> levelViews;
    MissingPatchSearch search;
    for (size_t axis = 0; axis < kLevelViewAxisCount; ++axis) {
        const LevelViewBasis basis = MakeLevelViewBasis(axis);
        DrawLevelViews(lod0, frame, basis, lod0Views);
        for (size_t level = 0; level < levels.size(); ++level) {
            DrawLevelViews(levels[level], frame, basis, levelViews);
            const bool knowsParts = !lod0.PartOfVertex.empty() && !levels[level].PartOfVertex.empty();
            for (size_t side = 0; side < lod0Views.size(); ++side)
                search.Widen(lod0Views[side], levelViews[side], knowsParts, widths[level]);
        }
    }
    Vector<float> patches(levels.size());
    for (size_t level = 0; level < levels.size(); ++level)
        patches[level] = static_cast<float>(widths[level]) / frame.CellsPerUnit;
    return patches;
}

} // namespace GameEngine
