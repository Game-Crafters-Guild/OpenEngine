#include "TerrainGrass/TerrainGrassRows.h"

#include "ModifierStack/TerrainModifierFootprint.h"
#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include "Mathematics/Interpolation.h"

#include <cmath>
#include <cstddef>

namespace GameEngine::TerrainECS
{

namespace
{

// Smoothstep of the volume's weight. Its slope is zero at both ends of the falloff, so the edge of a grass region
// shows no seam. Only grass uses it; the other effects ramp with ComputeWeight.
float32 GrassRegionEase(float32 weight)
{
    return weight * weight * (3.0f - 2.0f * weight);
}

uint8 ScaleByte(float32 scale)
{
    return static_cast<uint8>(std::lround(Math::Clamp01(scale) * 255.0f));
}

} // namespace

TerrainGrassRowComposer::TerrainGrassRowComposer(const TerrainGrassLattice& lattice,
                                                 std::span<const ResolvedModifier> modifiers)
    : m_Lattice(lattice)
    , m_Modifiers(modifiers)
{
    m_RowModifiers.reserve(modifiers.size());
}

void TerrainGrassRowComposer::ComposeRow(int32 z, int32 minX, int32 maxX, uint8* pixels, uint8* darkening)
{
    const TerrainGrassLattice& lattice = m_Lattice;
    const bool exact = !lattice.ExactX.empty();
    const float32 worldZ = lattice.OriginZ + lattice.SizeZ * (static_cast<float32>(z) / (lattice.Height - 1));
    const float64 exactZ = exact ? lattice.ExactZ[static_cast<std::size_t>(z)] : 0.0;
    m_RowModifiers.clear();
    for (const ResolvedModifier& mod : m_Modifiers)
        if (mod.Enabled && !(worldZ < mod.BoundsMinZ || worldZ > mod.BoundsMaxZ))
            m_RowModifiers.push_back(
                {&mod, !exact || BoxInNearBand(mod.BoundsMinX, mod.BoundsMinZ, mod.BoundsMaxX, mod.BoundsMaxZ)});
    for (int32 x = minX; x <= maxX; ++x)
    {
        const float32 worldX = lattice.OriginX + lattice.SizeX * (static_cast<float32>(x) / (lattice.Width - 1));
        float32 heightScale = 1.0f;
        float32 densityScale = 1.0f;
        float32 darkeningScale = 1.0f;
        for (const RowModifier& row : m_RowModifiers)
        {
            const ResolvedModifier& mod = *row.Mod;
            if (worldX < mod.BoundsMinX || worldX > mod.BoundsMaxX)
                continue;
            float32 sampleX = worldX;
            float32 sampleZ = worldZ;
            const ResolvedModifier& evaluated =
                row.InBand ? mod
                           : SampleFrameOf(mod, worldX, worldZ, lattice.ExactX[static_cast<std::size_t>(x)], exactZ,
                                           sampleX, sampleZ);
            const float32 rawWeight = ComputeWeight(evaluated, sampleX, sampleZ);
            const float32 linearWeight = std::isfinite(rawWeight) ? Math::Clamp01(rawWeight) : 0.0f;
            if (linearWeight <= 0.0f)
                continue;
            const float32 weight = GrassRegionEase(linearWeight);
            for (const ResolvedEffect& fx : mod.Effects)
            {
                if (fx.EffectKind != ResolvedEffect::Kind::Grass)
                    continue;
                heightScale += (Components::ClampTerrainGrassEffectScale(fx.Grass.HeightScale) - heightScale) * weight;
                densityScale += (Components::ClampTerrainGrassEffectScale(fx.Grass.DensityScale) - densityScale) * weight;
                darkeningScale +=
                    (Components::ClampTerrainGrassEffectScale(fx.Grass.GroundDarkeningScale) - darkeningScale) * weight;
            }
        }
        const std::size_t texel = static_cast<std::size_t>(x - minX);
        pixels[texel * kTerrainGrassFieldChannels] = ScaleByte(heightScale);
        pixels[texel * kTerrainGrassFieldChannels + 1u] = ScaleByte(densityScale);
        if (darkening)
            darkening[texel] = ScaleByte(darkeningScale);
    }
}

TerrainGrassWrite WriteTerrainGrassRow(TerrainGrassField& field, int32 z, int32 minX, uint32 count, const uint8* pixels,
                                       const uint8* darkening)
{
    TerrainGrassWrite write;
    const std::size_t first = static_cast<std::size_t>(z) * field.Width + static_cast<std::size_t>(minX);
    if (darkening)
        for (uint32 texel = 0; texel < count; ++texel)
        {
            uint8& stored = field.GroundDarkening[first + texel];
            const uint8 value = darkening[texel];
            if (stored == value)
                continue;
            write.NonNeutralDarkeningDelta += (value != 255 ? 1 : 0) - (stored != 255 ? 1 : 0);
            write.Changed = true;
            stored = value;
        }
    if (pixels)
        for (uint32 texel = 0; texel < count; ++texel)
        {
            uint8* const stored = &field.Pixels[(first + texel) * kTerrainGrassFieldChannels];
            const uint8 height = pixels[texel * kTerrainGrassFieldChannels];
            const uint8 density = pixels[texel * kTerrainGrassFieldChannels + 1u];
            if (stored[0] == height && stored[1] == density)
                continue;
            write.NonNeutralDelta +=
                (height != 255 || density != 255 ? 1 : 0) - (stored[0] != 255 || stored[1] != 255 ? 1 : 0);
            write.Changed = true;
            stored[0] = height;
            stored[1] = density;
        }
    return write;
}

void FinishTerrainGrassWrite(TerrainGrassField& field, const TerrainGrassWrite& write)
{
    field.NonNeutralTexels = static_cast<uint64>(static_cast<int64>(field.NonNeutralTexels) + write.NonNeutralDelta);
    field.NonNeutralDarkeningTexels =
        static_cast<uint64>(static_cast<int64>(field.NonNeutralDarkeningTexels) + write.NonNeutralDarkeningDelta);
    if (!field.NonNeutralTexels)
        std::vector<uint8>{}.swap(field.Pixels);
    if (!field.NonNeutralDarkeningTexels)
        std::vector<uint8>{}.swap(field.GroundDarkening);
}

bool AnyRegionDarkensGround(std::span<const ResolvedModifier> modifiers)
{
    for (const ResolvedModifier& mod : modifiers)
        for (const ResolvedEffect& fx : mod.Effects)
            if (fx.EffectKind == ResolvedEffect::Kind::Grass &&
                Components::ClampTerrainGrassEffectScale(fx.Grass.GroundDarkeningScale) < 1)
                return true;
    return false;
}

} // namespace GameEngine::TerrainECS
