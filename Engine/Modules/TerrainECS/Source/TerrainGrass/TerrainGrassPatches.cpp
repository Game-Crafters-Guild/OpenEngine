#include "TerrainGrass/TerrainGrassPatches.h"

#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainGrass/TerrainGrassRows.h"

#include <algorithm>
#include <cassert>
#include <cstddef>

namespace GameEngine::TerrainECS
{

namespace
{

std::size_t WidthOf(const BakeBandRegion& rect)
{
    return static_cast<std::size_t>(rect.MaxX - rect.MinX + 1);
}

std::size_t TexelsOf(const BakeBandRegion& rect)
{
    return WidthOf(rect) * static_cast<std::size_t>(rect.MaxZ - rect.MinZ + 1);
}

bool HoldsNonNeutral(const std::vector<uint8>& texels)
{
    return std::any_of(texels.begin(), texels.end(), [](uint8 value) { return value != 255; });
}

} // namespace

void ComposeTerrainGrassPatches(TerrainGrassPatches& patches, const TerrainGrassLattice& lattice,
                                std::span<const ResolvedModifier> modifiers, JobSystem::WorkStealingThreadPool* jobs)
{
    std::vector<std::size_t> firstTexel;
    firstTexel.reserve(patches.Rects.size());
    std::size_t texels = 0;
    for (const BakeBandRegion& rect : patches.Rects)
    {
        firstTexel.push_back(texels);
        texels += TexelsOf(rect);
    }
    const bool darkens = patches.FieldHasDarkening || AnyRegionDarkensGround(modifiers);
    patches.Pixels.resize(texels * kTerrainGrassFieldChannels);
    patches.GroundDarkening.resize(darkens ? texels : 0u);
    RunRowBands(jobs, patches.Rects, kBakeBandRows, ShortLastBand::Kept,
                [&patches, &lattice, modifiers, &firstTexel, darkens](std::size_t index, int32 minX, int32 maxX, int32 z0,
                                                                      int32 z1) {
                    TerrainGrassRowComposer composer(lattice, modifiers);
                    const BakeBandRegion& rect = patches.Rects[index];
                    for (int32 z = z0; z <= z1; ++z)
                    {
                        const std::size_t texel =
                            firstTexel[index] + static_cast<std::size_t>(z - rect.MinZ) * WidthOf(rect);
                        composer.ComposeRow(z, minX, maxX, &patches.Pixels[texel * kTerrainGrassFieldChannels],
                                            darkens ? &patches.GroundDarkening[texel] : nullptr);
                    }
                });
    const std::size_t fieldTexels = static_cast<std::size_t>(lattice.Width) * lattice.Height;
    if (!patches.FieldHasPixels && HoldsNonNeutral(patches.Pixels))
        patches.NeutralPixels.assign(fieldTexels * kTerrainGrassFieldChannels, 255);
    if (!patches.FieldHasDarkening && HoldsNonNeutral(patches.GroundDarkening))
        patches.NeutralDarkening.assign(fieldTexels, 255);
}

void WriteTerrainGrassPatches(TerrainGrassPatches& patches, TerrainGrassField& field)
{
    assert(field.Initialized && patches.FieldHasPixels == field.IsActive() &&
           patches.FieldHasDarkening == !field.GroundDarkening.empty());
    if (!patches.NeutralPixels.empty())
        field.Pixels = std::move(patches.NeutralPixels);
    if (!patches.NeutralDarkening.empty())
        field.GroundDarkening = std::move(patches.NeutralDarkening);
    TerrainGrassWrite total;
    std::size_t texel = 0;
    for (const BakeBandRegion& rect : patches.Rects)
    {
        const std::size_t width = WidthOf(rect);
        TerrainGrassWrite written;
        for (int32 z = rect.MinZ; z <= rect.MaxZ; ++z, texel += width)
            written.Add(WriteTerrainGrassRow(
                field, z, rect.MinX, static_cast<uint32>(width),
                field.IsActive() ? &patches.Pixels[texel * kTerrainGrassFieldChannels] : nullptr,
                field.GroundDarkening.empty() ? nullptr : &patches.GroundDarkening[texel]));
        if (written.Changed)
        {
            field.MarkDirty(static_cast<uint32>(rect.MinX), static_cast<uint32>(rect.MinZ),
                            static_cast<uint32>(rect.MaxX) + 1u, static_cast<uint32>(rect.MaxZ) + 1u);
            field.ColorChanges.Add(rect);
        }
        total.Add(written);
    }
    FinishTerrainGrassWrite(field, total);
    if (total.Changed)
        ++field.Version;
}

} // namespace GameEngine::TerrainECS
