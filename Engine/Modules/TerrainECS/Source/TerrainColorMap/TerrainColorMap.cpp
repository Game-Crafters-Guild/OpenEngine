#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/YawRotation.h"
#include "TerrainColorMapCompose.h"
#include "TerrainRowBands.h"

#include "ModifierStack/TerrainModifierFootprint.h"
#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Terrain/TerrainGrassCoverage.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <span>

namespace GameEngine::TerrainECS
{
namespace
{

// Linear values per step of the encode table: fine enough that every sRGB byte boundary falls
// between two entries, including the darkest steps (byte 1 decodes to 0.0003 linear).
constexpr uint32 kSrgbEncodeSteps = 65535u;

const std::array<uint8, kSrgbEncodeSteps + 1>& SrgbEncodeTable()
{
    static const std::array<uint8, kSrgbEncodeSteps + 1> kTable = []
    {
        std::array<uint8, kSrgbEncodeSteps + 1> table{};
        for (uint32 i = 0; i <= kSrgbEncodeSteps; ++i)
        {
            const float32 linear = static_cast<float32>(i) / static_cast<float32>(kSrgbEncodeSteps);
            table[i] = static_cast<uint8>(std::lround(Detail::LinearChannelToSRGB(linear) * 255.0f));
        }
        return table;
    }();
    return kTable;
}

// One color zone, hoisted out of the per-texel loop: the zone's turn and extents that map a world
// sample into the payload's UV, and its premultiplied texels. A zone in the near band evaluates at the
// frame values with no test per texel; past it a texel evaluates the zone in its own frame (SampleFrameOf).
struct ZoneSampler
{
    const ResolvedModifier* Zone = nullptr;
    Mathematics::YawRotation Turn;
    float32 InvExtX = 0.0f, InvExtZ = 0.0f;
    bool InBand = true;
};

// Bilinear read of byte channel `channel` of a `channels`-wide lattice at UV (u, v), texel centres
// on the UV corners. Exact at a lattice point.
float32 SampleBytesBilinear(const uint8* texels, uint32 width, uint32 height, uint32 channels, uint32 channel,
                            float32 u, float32 v)
{
    const float32 fx = Math::Clamp01(u) * static_cast<float32>(width - 1);
    const float32 fz = Math::Clamp01(v) * static_cast<float32>(height - 1);
    const uint32 x0 = std::min(static_cast<uint32>(fx), width - 1);
    const uint32 z0 = std::min(static_cast<uint32>(fz), height - 1);
    const uint32 x1 = std::min(x0 + 1, width - 1);
    const uint32 z1 = std::min(z0 + 1, height - 1);
    const float32 tx = fx - static_cast<float32>(x0);
    const float32 tz = fz - static_cast<float32>(z0);
    const auto at = [&](uint32 x, uint32 z)
    { return static_cast<float32>(texels[(static_cast<size_t>(z) * width + x) * channels + channel]); };
    const float32 a = at(x0, z0) + (at(x1, z0) - at(x0, z0)) * tx;
    const float32 b = at(x0, z1) + (at(x1, z1) - at(x0, z1)) * tx;
    return a + (b - a) * tz;
}

// The four channel weights of the splat at lattice sample (x, z), normalized as the ground
// normalizes them: an all-zero texel reads as channel 0.
void ReadSplatWeights(const TerrainColorComposeInputs& in, uint32 x, uint32 z, float32 (&weights)[4])
{
    const TerrainColorSplatSource& splat = in.Splat;
    weights[0] = weights[1] = weights[2] = weights[3] = 0.0f;
    if (splat.Texels && splat.Width == in.Width && splat.Height == in.Height)
    {
        const uint8* texel = splat.Texels + (static_cast<size_t>(z) * in.Width + x) * 4u;
        for (uint32 c = 0; c < 4u; ++c)
            weights[c] = static_cast<float32>(texel[c]) / 255.0f;
    }
    else if (splat.Texels && splat.Width >= 2 && splat.Height >= 2)
    {
        const float32 u = static_cast<float32>(x) / static_cast<float32>(in.Width - 1);
        const float32 v = static_cast<float32>(z) / static_cast<float32>(in.Height - 1);
        for (uint32 c = 0; c < 4u; ++c)
            weights[c] = SampleBytesBilinear(splat.Texels, splat.Width, splat.Height, 4u, c, u, v) / 255.0f;
    }
    const float32 sum = weights[0] + weights[1] + weights[2] + weights[3];
    if (sum > 0.0f)
        for (float32& w : weights)
            w /= sum;
    else
        weights[0] = 1.0f;
}

// The grass control scales at a world sample: height, density and Darken Ground, 1 where the
// field holds nothing.
void ReadGrassScales(const TerrainColorGrassSource& grass, float32 worldX, float32 worldZ, float32& heightScale,
                     float32& densityScale, float32& darkeningScale)
{
    heightScale = densityScale = darkeningScale = 1.0f;
    const TerrainGrassField* field = grass.Field;
    if (!field || field->Width < 2 || field->Height < 2 || grass.SizeX <= 0.0f || grass.SizeZ <= 0.0f)
        return;
    const float32 u = (worldX - grass.OriginX) / grass.SizeX;
    const float32 v = (worldZ - grass.OriginZ) / grass.SizeZ;
    if (field->IsActive())
    {
        heightScale = SampleBytesBilinear(field->Pixels.data(), field->Width, field->Height,
                                          kTerrainGrassFieldChannels, 0, u, v) / 255.0f;
        densityScale = SampleBytesBilinear(field->Pixels.data(), field->Width, field->Height,
                                           kTerrainGrassFieldChannels, 1, u, v) / 255.0f;
    }
    if (!field->GroundDarkening.empty())
        darkeningScale =
            SampleBytesBilinear(field->GroundDarkening.data(), field->Width, field->Height, 1u, 0, u, v) / 255.0f;
}

// A volume writer carries its Color effect as its only effect (the gather's split).
bool IsColorEffectWriter(const ResolvedModifier& zone)
{
    return zone.ModType == ResolvedModifier::Type::Volume && zone.Effects.size() == 1
        && zone.Effects[0].EffectKind == ResolvedEffect::Kind::Color;
}

bool ZoneReaches(const ResolvedModifier& zone, const TerrainColorComposeInputs& in)
{
    const bool hasContent = IsColorEffectWriter(zone)
        ? zone.Effects[0].Color.Strength > 0.0f
        : zone.ModType == ResolvedModifier::Type::ColorZone && zone.ZoneTexels.IsLoaded()
              && zone.ZoneTexels.Width() > 0 && zone.ZoneTexels.Height() > 0;
    return zone.Enabled && hasContent
        && ModifierBoundsOverlap(zone, in.OriginX, in.OriginZ, in.OriginX + in.SizeX, in.OriginZ + in.SizeZ);
}

// The zone's premultiplied color (xyz, rgb x weight) and weight (w) at payload UV (u, v), bilinear with
// texel centers on the UV corners, as the sculpt and paint zones sample. Premultiplied before the
// filter, so a written texel beside an unwritten one filters to the half mix.
Mathematics::Vector4 SampleZonePremultiplied(const ZoneTexelView& texels, float32 u, float32 v)
{
    const ZoneBilinearCorners c = texels.BilinearCorners(u, v);
    const float32 corners[4] = {(1.0f - c.Tx) * (1.0f - c.Tz), c.Tx * (1.0f - c.Tz), (1.0f - c.Tx) * c.Tz, c.Tx * c.Tz};
    Mathematics::Vector4 sum(0.0f, 0.0f, 0.0f, 0.0f);
    for (uint32 i = 0; i < 4; ++i)
    {
        const float32* texel = reinterpret_cast<const float32*>(c.Texels[i]);
        const float32 weight = Math::Clamp01(texel[3]);
        const float32 k = corners[i] * weight;
        sum.x += Math::Clamp01(texel[0]) * k;
        sum.y += Math::Clamp01(texel[1]) * k;
        sum.z += Math::Clamp01(texel[2]) * k;
        sum.w += k;
    }
    return sum;
}

// Composes `sampler`'s zone over `texel` at the frame values (worldX, worldZ), whose exact world position is
// (exactX, exactZ); a zone in the near band does not read the exact position.
void ComposeZone(const ZoneSampler& sampler, float32 worldX, float32 worldZ, float64 exactX, float64 exactZ,
                 Mathematics::Vector4& texel)
{
    const ResolvedModifier& zone = *sampler.Zone;
    if (worldX < zone.BoundsMinX || worldX > zone.BoundsMaxX || worldZ < zone.BoundsMinZ
        || worldZ > zone.BoundsMaxZ)
        return;
    float32 sampleX = worldX;
    float32 sampleZ = worldZ;
    const ResolvedModifier& evaluated =
        sampler.InBand ? zone : SampleFrameOf(zone, worldX, worldZ, exactX, exactZ, sampleX, sampleZ);
    const float32 rawFalloff = ComputeWeight(evaluated, sampleX, sampleZ);
    const float32 falloff = std::isfinite(rawFalloff) ? Math::Clamp01(rawFalloff) : 0.0f;
    if (falloff <= 0.0f)
        return;
    if (IsColorEffectWriter(zone))
    {
        const ResolvedEffect::ColorParams& effect = zone.Effects[0].Color;
        const float32 weight = effect.Strength * falloff;
        const Mathematics::Vector4 linear(effect.Linear.r, effect.Linear.g, effect.Linear.b, 1.0f);
        CompositePremultipliedOver(texel, linear * weight);
        return;
    }
    const Mathematics::Vector2 local =
        sampler.Turn.ToLocal(sampleX - evaluated.Position.x, sampleZ - evaluated.Position.z);
    const Mathematics::Vector4 sample = SampleZonePremultiplied(zone.ZoneTexels, 0.5f + 0.5f * local.x * sampler.InvExtX,
                                                                0.5f + 0.5f * local.y * sampler.InvExtZ);
    CompositePremultipliedOver(texel, sample * falloff);
}

// The ground write's weight at one sample: Amount x the Darken Ground scale x the field coverage
// of the normalized splat `weights` under the grass control scales.
float32 TerrainColorGroundWriteWeight(const TerrainColorGroundWrite& write, const float32 (&weights)[4],
                                      bool hasSplatmap, float32 heightScale, float32 densityScale,
                                      float32 darkeningScale)
{
    if (!write.Enabled)
        return 0.0f;
    const float32 coverage = Terrain::GrassFieldCoverage(
        Terrain::GrassSplatCoverage(weights, write.GrassLayer, write.MaskThreshold, hasSplatmap), heightScale,
        densityScale);
    return Math::Clamp01(write.Amount) * Math::Clamp01(darkeningScale) * coverage;
}

// True when a writer reaches the lattice, so the map has content to hold.
bool TerrainColorHasWriters(const TerrainColorComposeInputs& inputs)
{
    if (inputs.Write.Enabled && inputs.Write.Amount > 0.0f)
        return true;
    return std::any_of(inputs.Zones.begin(), inputs.Zones.end(),
                       [&](const ResolvedModifier& zone) { return ZoneReaches(zone, inputs); });
}

// Composes the inclusive texel rect [minX, maxX] x [minZ, maxZ] of `map` from identity through every writer. Writes no
// texel outside the rect, so disjoint rects compose on separate threads. Returns whether a texel changed.
bool ComposeRows(TerrainColorMap& map, const TerrainColorComposeInputs& inputs, std::span<const ZoneSampler> zones,
                 int32 minX, int32 maxX, int32 minZ, int32 maxZ)
{
    const bool exact = !inputs.ExactX.empty();
    const bool writeOn = inputs.Write.Enabled && inputs.Write.Amount > 0.0f;
    bool changed = false;
    const float32 stepX = inputs.SizeX / static_cast<float32>(inputs.Width - 1);
    const float32 stepZ = inputs.SizeZ / static_cast<float32>(inputs.Height - 1);
    for (int32 z = minZ; z <= maxZ; ++z)
    {
        const float32 worldZ = inputs.OriginZ + stepZ * static_cast<float32>(z);
        const float64 exactZ = exact ? inputs.ExactZ[static_cast<std::size_t>(z)] : 0.0;
        for (int32 x = minX; x <= maxX; ++x)
        {
            const float32 worldX = inputs.OriginX + stepX * static_cast<float32>(x);
            const float64 exactX = exact ? inputs.ExactX[static_cast<std::size_t>(x)] : 0.0;
            Mathematics::Vector4 texel(0.0f, 0.0f, 0.0f, 0.0f);
            if (writeOn)
            {
                float32 weights[4];
                ReadSplatWeights(inputs, static_cast<uint32>(x), static_cast<uint32>(z), weights);
                float32 heightScale = 1.0f, densityScale = 1.0f, darkeningScale = 1.0f;
                ReadGrassScales(inputs.Grass, worldX, worldZ, heightScale, densityScale, darkeningScale);
                const float32 weight = TerrainColorGroundWriteWeight(inputs.Write, weights, inputs.Splat.HasSplatmap,
                                                                     heightScale, densityScale, darkeningScale);
                if (weight > 0.0f)
                {
                    const Mathematics::Vector4 soil(inputs.Write.SoilLinear.r, inputs.Write.SoilLinear.g,
                                                    inputs.Write.SoilLinear.b, 1.0f);
                    CompositePremultipliedOver(texel, soil * weight);
                }
            }
            for (const ZoneSampler& zone : zones)
                ComposeZone(zone, worldX, worldZ, exactX, exactZ, texel);
            const uint8 encoded[4] = {EncodeLinearToSrgbByte(texel.x), EncodeLinearToSrgbByte(texel.y),
                                      EncodeLinearToSrgbByte(texel.z),
                                      static_cast<uint8>(std::lround(Math::Clamp01(texel.w) * 255.0f))};
            uint8* stored = map.Pixels.data() + (static_cast<size_t>(z) * inputs.Width + x) * kTerrainColorMapChannels;
            if (std::equal(encoded, encoded + 4, stored))
                continue;
            std::copy(encoded, encoded + 4, stored);
            changed = true;
        }
    }
    return changed;
}

} // namespace

const std::array<float32, 256>& SrgbByteToLinearTable()
{
    static const std::array<float32, 256> kTable = []
    {
        std::array<float32, 256> table{};
        for (uint32 byte = 0; byte < table.size(); ++byte)
            table[byte] = Detail::SRGBChannelToLinear(static_cast<float32>(byte) / 255.0f);
        return table;
    }();
    return kTable;
}

uint8 EncodeLinearToSrgbByte(float32 linear)
{
    const float32 clamped = std::isfinite(linear) ? Math::Clamp01(linear) : 0.0f;
    return SrgbEncodeTable()[static_cast<uint32>(clamped * static_cast<float32>(kSrgbEncodeSteps) + 0.5f)];
}

void CompositePremultipliedOver(Mathematics::Vector4& texel, const Mathematics::Vector4& premultiplied)
{
    const float32 keep = 1.0f - Math::Clamp01(premultiplied.w);
    texel.x = premultiplied.x + texel.x * keep;
    texel.y = premultiplied.y + texel.y * keep;
    texel.z = premultiplied.z + texel.z * keep;
    texel.w = Math::Clamp01(premultiplied.w) + texel.w * keep;
}

void ComposeTerrainColorMap(TerrainColorMap& map, const TerrainColorComposeInputs& inputs,
                            std::span<const BakeBandRegion> rects, JobSystem::WorkStealingThreadPool* pool)
{
    const uint32 width = inputs.Width;
    const uint32 height = inputs.Height;
    if (width < 2 || height < 2 || !std::isfinite(inputs.SizeX) || !std::isfinite(inputs.SizeZ)
        || inputs.SizeX <= 0.0f || inputs.SizeZ <= 0.0f)
        return;
    const bool exact = !inputs.ExactX.empty();
    assert((!exact && inputs.ExactZ.empty()
            && LatticeInNearBand(inputs.OriginX, inputs.OriginZ, inputs.SizeX, inputs.SizeZ))
           || (inputs.ExactX.size() == width && inputs.ExactZ.size() == height));

    const bool resized = map.Width != width || map.Height != height;
    const auto markWhole = [&]
    {
        ++map.Version;
        map.Dirty = true;
        map.DirtyMinX = map.DirtyMinZ = 0;
        map.DirtyMaxX = width;
        map.DirtyMaxZ = height;
    };
    if (!TerrainColorHasWriters(inputs))
    {
        const bool wasActive = map.IsActive();
        std::vector<uint8>{}.swap(map.Pixels);
        map.Width = width;
        map.Height = height;
        map.Initialized = true;
        if (wasActive)
            markWhole();
        return;
    }

    const bool fresh = resized || !map.IsActive();
    if (fresh)
    {
        map.Width = width;
        map.Height = height;
        map.Pixels.assign(static_cast<size_t>(width) * height * kTerrainColorMapChannels, 0);
    }
    const BakeBandRegion wholeMap{0, 0, static_cast<int32>(width) - 1, static_cast<int32>(height) - 1};
    if (fresh || rects.empty())
        rects = {&wholeMap, 1};

    std::vector<ZoneSampler> zones;
    zones.reserve(inputs.Zones.size());
    for (const ResolvedModifier& zone : inputs.Zones)
    {
        if (!ZoneReaches(zone, inputs))
            continue;
        ZoneSampler& sampler = zones.emplace_back();
        sampler.Zone = &zone;
        sampler.Turn = Mathematics::YawRotation::FromRadians(zone.YawRadians);
        sampler.InvExtX = zone.RectHalfX > 0.0f ? 1.0f / zone.RectHalfX : 0.0f;
        sampler.InvExtZ = zone.RectHalfZ > 0.0f ? 1.0f / zone.RectHalfZ : 0.0f;
        sampler.InBand = !exact || BoxInNearBand(zone.BoundsMinX, zone.BoundsMinZ, zone.BoundsMaxX, zone.BoundsMaxZ);
    }

    std::atomic<bool> changed = false;
    RunRowBands(pool, rects, kBakeBandRows, ShortLastBand::Kept,
                [&](std::size_t, int32 bandMinX, int32 bandMaxX, int32 bandMinZ, int32 bandMaxZ)
                {
                    if (ComposeRows(map, inputs, zones, bandMinX, bandMaxX, bandMinZ, bandMaxZ))
                        changed.store(true, std::memory_order_relaxed);
                });

    map.Initialized = true;
    if (fresh)
    {
        markWhole();
        return;
    }
    if (!changed)
        return;
    ++map.Version;
    for (const BakeBandRegion& rect : rects)
        map.MarkDirty(static_cast<uint32>(rect.MinX), static_cast<uint32>(rect.MinZ), static_cast<uint32>(rect.MaxX) + 1u,
                      static_cast<uint32>(rect.MaxZ) + 1u);
}

} // namespace GameEngine::TerrainECS
