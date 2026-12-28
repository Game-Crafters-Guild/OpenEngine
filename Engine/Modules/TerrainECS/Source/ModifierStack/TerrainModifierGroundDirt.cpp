#include "ModifierStack/TerrainModifierGroundDirt.h"

#include "TerrainECS/TerrainBakeFrame.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainRowBands.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

namespace GameEngine::TerrainECS
{

namespace
{

// `value` rounded to 32 bits toward `toward`: never past `value` on the other side.
float32 RoundToward(float64 value, float32 toward)
{
    const float32 rounded = static_cast<float32>(value);
    const bool past = toward < 0.0f ? rounded > value : rounded < value;
    return past ? std::nextafter(rounded, toward) : rounded;
}

} // namespace

GroundBox FrameGroundDirt::Bounds() const
{
    assert(Any());
    GroundBox bounds = Boxes.front();
    for (const GroundBox& box : Boxes)
    {
        bounds.MinX = std::min(bounds.MinX, box.MinX);
        bounds.MinZ = std::min(bounds.MinZ, box.MinZ);
        bounds.MaxX = std::max(bounds.MaxX, box.MaxX);
        bounds.MaxZ = std::max(bounds.MaxZ, box.MaxZ);
    }
    return bounds;
}

void GroundDirt::Add(const Mathematics::WorldBounds& box)
{
    if (box.Min.X <= box.Max.X && box.Min.Z <= box.Max.Z)
        Boxes.push_back(box);
}

FrameGroundDirt GroundDirt::InFrame(const TerrainBakeFrame& frame) const
{
    constexpr float32 inf = std::numeric_limits<float32>::infinity();
    const float64 anchorX = frame.Anchor().X;
    const float64 anchorZ = frame.Anchor().Z;
    FrameGroundDirt local;
    local.Boxes.reserve(Boxes.size());
    for (const Mathematics::WorldBounds& box : Boxes)
        local.Boxes.push_back(GroundBox{RoundToward(box.Min.X - anchorX, -inf), RoundToward(box.Min.Z - anchorZ, -inf),
                                        RoundToward(box.Max.X - anchorX, inf), RoundToward(box.Max.Z - anchorZ, inf)});
    return local;
}

void AppendSampleRects(const FrameGroundDirt& dirt, const GroundLattice& lattice, int32 pad, int32 reach,
                       std::vector<BakeBandRegion>& rects)
{
    if (lattice.Width < 2u || lattice.Height < 2u)
        return;
    const int32 lastX = static_cast<int32>(lattice.Width) - 1;
    const int32 lastZ = static_cast<int32>(lattice.Height) - 1;
    const float32 spacingX = lattice.SizeX / static_cast<float32>(lastX);
    const float32 spacingZ = lattice.SizeZ / static_cast<float32>(lastZ);
    const float32 reachX = static_cast<float32>(reach) * spacingX;
    const float32 reachZ = static_cast<float32>(reach) * spacingZ;
    for (const GroundBox& box : dirt.Boxes)
    {
        if (box.MaxX + reachX < lattice.OriginX || box.MinX - reachX > lattice.OriginX + lattice.SizeX ||
            box.MaxZ + reachZ < lattice.OriginZ || box.MinZ - reachZ > lattice.OriginZ + lattice.SizeZ)
            continue;
        const BakeBandRegion rect{std::max(0, ModifierSampleIndex(box.MinX, lattice.OriginX, spacingX) - pad),
                                  std::max(0, ModifierSampleIndex(box.MinZ, lattice.OriginZ, spacingZ) - pad),
                                  std::min(lastX, ModifierSampleIndex(box.MaxX, lattice.OriginX, spacingX) + 1 + pad),
                                  std::min(lastZ, ModifierSampleIndex(box.MaxZ, lattice.OriginZ, spacingZ) + 1 + pad)};
        if (rect.MinX <= rect.MaxX && rect.MinZ <= rect.MaxZ)
            rects.push_back(rect);
    }
}

} // namespace GameEngine::TerrainECS
