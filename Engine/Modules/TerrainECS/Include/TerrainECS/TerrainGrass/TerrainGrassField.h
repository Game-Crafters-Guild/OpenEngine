#pragma once

#include "TerrainECS/ChangedTexels.h"
#include "TerrainECS/TerrainFieldData.h"
#include "Types/Types.h"
#include <vector>
#include <span>

namespace JobSystem { class WorkStealingThreadPool; }

namespace GameEngine::TerrainECS
{

// Channels a control texel carries, in order: height target, density target.
// The GPU side is R8G8_UNORM, so this is also the CPU bytes per texel. Both
// channels are continuous and sampled through a LINEAR clamp sampler — a future
// discrete channel (a grass profile index) cannot simply join them here, because
// filtering would blend two indices into a third that names nothing.
inline constexpr uint32 kTerrainGrassFieldChannels = 2u;

// Derived grass control data. RG8 stores height/density targets, with 255/255
// exactly neutral. Empty Pixels means a neutral field and needs no GPU texture.
// IsActive answers for the uploaded RG8 only; GroundDarkening is never uploaded.
// The terrain compositor owns these bytes; neither height nor splat versions
// change when they change. Dimensions also record a neutral tile's bake lattice.
struct TerrainGrassField : TerrainFieldData
{
    // The composed Darken Ground scale of the regions (TerrainGrassEffect::GroundDarkeningScale),
    // R8, 255 is 1. CPU only: the colour map's ground write reads it at bake and nothing uploads
    // it. Empty means 1 everywhere. On the same lattice as Pixels, and its changes move Version.
    std::vector<uint8> GroundDarkening;
    uint64 AppliedHash = 0;
    uint64 NonNeutralTexels = 0;
    uint64 NonNeutralDarkeningTexels = 0;
    // The texels that changed after version ColorReadVersion, at which the color map last read the field
    // (TerrainColorMapBaker takes them). A map composed from another version reads the whole field again.
    ChangedTexels ColorChanges;
    uint64 ColorReadVersion = 0;

    // True when grass placement on its terrain must wait for this field on the GPU: an active
    // field, or one whose first compose has not landed, which would otherwise read as neutral.
    bool GatesPlacement() const { return !Initialized || IsActive(); }
};

struct ResolvedModifier;

// Re-evaluate the whole field from neutral through the ordered targets. No
// height/splat data is read (ComposeTerrainGrassPatches composes a part).
// With `jobs`, a field as large as the parallel ground bake's threshold is
// composed in row bands across the pool, the ground bake's banding (legal from a
// pool worker); the bytes are those of the serial walk.
//
// `exactX` and `exactZ` hold the exact world position of each column and row (FillExactGridAxes, or the
// page lattice's). A sample past the near band evaluates each region in its own frame from them. They are
// empty only for a lattice inside the near band, where every sample evaluates at its frame value.
void ComposeTerrainGrassField(TerrainGrassField& field, uint32 width, uint32 height,
                              float32 sizeX, float32 sizeZ, float32 originX, float32 originZ,
                              std::span<const float64> exactX, std::span<const float64> exactZ,
                              std::span<const ResolvedModifier> modifiers,
                              JobSystem::WorkStealingThreadPool* jobs = nullptr);

} // namespace GameEngine::TerrainECS
