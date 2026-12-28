#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainGrass/TerrainGrassRows.h"
#include "TerrainRowBands.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <vector>

namespace GameEngine::TerrainECS
{
namespace
{

// Composes the columns [minX, maxX] of the rows [z0, z1] and writes them into `field`.
TerrainGrassWrite ComposeBand(TerrainGrassField& field, const TerrainGrassLattice& lattice,
                              std::span<const ResolvedModifier> modifiers, int32 minX, int32 maxX, int32 z0, int32 z1)
{
    const uint32 count = static_cast<uint32>(maxX - minX + 1);
    TerrainGrassRowComposer composer(lattice, modifiers);
    std::vector<uint8> pixels(static_cast<std::size_t>(count) * kTerrainGrassFieldChannels);
    std::vector<uint8> darkening(field.GroundDarkening.empty() ? 0u : count);
    uint8* const darkeningRow = darkening.empty() ? nullptr : darkening.data();
    TerrainGrassWrite written;
    for (int32 z = z0; z <= z1; ++z)
    {
        composer.ComposeRow(z, minX, maxX, pixels.data(), darkeningRow);
        written.Add(WriteTerrainGrassRow(field, z, minX, count, pixels.data(), darkeningRow));
    }
    return written;
}

} // namespace

void ComposeTerrainGrassField(TerrainGrassField& field, uint32 width, uint32 height,
                              float32 sizeX, float32 sizeZ, float32 originX, float32 originZ,
                              std::span<const float64> exactX, std::span<const float64> exactZ,
                              std::span<const ResolvedModifier> modifiers,
                              JobSystem::WorkStealingThreadPool* jobs)
{
    if (width < 2 || height < 2 || !std::isfinite(sizeX) || !std::isfinite(sizeZ)
        || !std::isfinite(originX) || !std::isfinite(originZ)
        || sizeX <= 0 || sizeZ <= 0) return;
    assert((exactX.empty() && exactZ.empty() && LatticeInNearBand(originX, originZ, sizeX, sizeZ))
           || (exactX.size() == width && exactZ.size() == height));
    const bool firstComposition = !field.Initialized;
    const bool resized = field.Width != width || field.Height != height;
    bool changed = resized && field.IsActive();
    if (resized)
    {
        changed = changed || !field.GroundDarkening.empty();
        field.Pixels.clear();
        field.GroundDarkening.clear();
        field.NonNeutralTexels = 0;
        field.NonNeutralDarkeningTexels = 0;
        field.Width = width; field.Height = height;
    }
    int32 minX = 0;
    int32 minZ = 0;
    int32 maxX = static_cast<int32>(width) - 1;
    int32 maxZ = static_cast<int32>(height) - 1;
    // A fresh field is implicit white. Only targets below one can make it
    // nonneutral, so avoid scanning an entire large terrain for a small region.
    // Neutral restorers are still evaluated inside this union in stack order.
    if (field.Pixels.empty() && field.GroundDarkening.empty() && !modifiers.empty())
    {
        int32 loX = width, loZ = height, hiX = -1, hiZ = -1;
        for (const auto& mod : modifiers)
        {
            if (!mod.Enabled || mod.Weight <= 0
                || std::isnan(mod.BoundsMinX) || std::isnan(mod.BoundsMaxX)
                || std::isnan(mod.BoundsMinZ) || std::isnan(mod.BoundsMaxZ)
                || mod.BoundsMaxX < originX || mod.BoundsMinX > originX + sizeX
                || mod.BoundsMaxZ < originZ || mod.BoundsMinZ > originZ + sizeZ) continue;
            const bool lowers = std::any_of(mod.Effects.begin(), mod.Effects.end(), [](const auto& fx) {
                return fx.EffectKind == ResolvedEffect::Kind::Grass
                    && (Components::ClampTerrainGrassEffectScale(fx.Grass.HeightScale) < 1
                        || Components::ClampTerrainGrassEffectScale(fx.Grass.DensityScale) < 1
                        || Components::ClampTerrainGrassEffectScale(fx.Grass.GroundDarkeningScale) < 1);
            });
            if (!lowers) continue;
            loX = std::min(loX, AxisSample(mod.BoundsMinX, originX, sizeX, width, false));
            loZ = std::min(loZ, AxisSample(mod.BoundsMinZ, originZ, sizeZ, height, false));
            hiX = std::max(hiX, AxisSample(mod.BoundsMaxX, originX, sizeX, width, true));
            hiZ = std::max(hiZ, AxisSample(mod.BoundsMaxZ, originZ, sizeZ, height, true));
        }
        minX = std::max(minX, loX); minZ = std::max(minZ, loZ);
        maxX = std::min(maxX, hiX); maxZ = std::min(maxZ, hiZ);
        if (minX > maxX || minZ > maxZ)
        {
            std::vector<uint8>{}.swap(field.Pixels);
            field.Initialized = true;
            // A resized former active field still has to retire its old image.
            if (changed)
            {
                ++field.Version;
                field.Dirty = true;
                field.ColorChanges.MarkWhole();
            }
            return;
        }
    }
    if (modifiers.empty())
    {
        changed |= field.IsActive() || !field.GroundDarkening.empty();
        std::vector<uint8>{}.swap(field.Pixels);
        std::vector<uint8>{}.swap(field.GroundDarkening);
        field.NonNeutralTexels = 0;
        field.NonNeutralDarkeningTexels = 0;
        minX = minZ = 0; maxX = width - 1; maxZ = height - 1;
    }
    else
    {
        // A neutral field is allocated white for the bands to write into, and released again below
        // when nothing in it is nonneutral. The darkening channel likewise, when the field holds one
        // or a region darkens the ground.
        if (field.Pixels.empty())
            field.Pixels.assign(static_cast<size_t>(width) * height * kTerrainGrassFieldChannels, 255);
        if (field.GroundDarkening.empty() && AnyRegionDarkensGround(modifiers))
            field.GroundDarkening.assign(static_cast<size_t>(width) * height, 255);
        // Row bands across the pool for a large rectangle (RunRowBands); a band split is the serial
        // walk in another order.
        const TerrainGrassLattice lattice{width, height, sizeX, sizeZ, originX, originZ, exactX, exactZ};
        const BakeBandRegion rect{minX, minZ, maxX, maxZ};
        std::mutex totalMutex;
        TerrainGrassWrite total;
        RunRowBands(jobs, {&rect, 1}, kBakeBandRows, ShortLastBand::Kept,
                    [&field, &lattice, &total, &totalMutex, modifiers](std::size_t, int32 x0, int32 x1, int32 z0, int32 z1) {
                        const TerrainGrassWrite band = ComposeBand(field, lattice, modifiers, x0, x1, z0, z1);
                        const std::scoped_lock lock(totalMutex);
                        total.Add(band);
                    });
        FinishTerrainGrassWrite(field, total);
        changed |= total.Changed;
    }
    field.Initialized = true;
    if (changed)
    {
        ++field.Version;
        // A new/replaced CPU field must replace the whole destination,
        // even if its new local Version coincides with an old tile's one.
        if (resized || firstComposition)
        {
            field.Dirty = false;
            field.MarkDirty(0, 0, width, height);
            field.ColorChanges.MarkWhole();
        }
        else
        {
            field.MarkDirty(static_cast<uint32>(minX), static_cast<uint32>(minZ), static_cast<uint32>(maxX) + 1u,
                            static_cast<uint32>(maxZ) + 1u);
            field.ColorChanges.Add(BakeBandRegion{minX, minZ, maxX, maxZ});
        }
    }
}

} // namespace GameEngine::TerrainECS
