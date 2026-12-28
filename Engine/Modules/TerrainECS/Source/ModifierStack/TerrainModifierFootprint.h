#pragma once

#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Mathematics/WorldBounds.h"
#include "TerrainECS/DirtyRegionLog.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "Types/Types.h"

#include <cmath>
#include <deque>
#include <vector>

namespace GameEngine::Mathematics
{
struct Rect;
}

namespace GameEngine::Components
{
struct SplineComponent;
struct WorldTransform;
} // namespace GameEngine::Components

namespace GameEngine::Spline
{
class SplineData;
}

namespace GameEngine::SplineECS
{
class SplineService;
}

namespace GameEngine::TerrainECS
{

// The footprint of a modifier: where on the ground it reaches. The bake's gather and the modifier
// stack query (CollectTerrainModifierStack) both resolve a footprint through these, so the two
// agree on which terrain a modifier reaches.

// The XZ scale of a world transform: the lengths of its first and third basis columns.
void ExtractXZScale(const Components::WorldTransform& xf, float32& scaleX, float32& scaleZ);

// A volume's authored shape as the resolved shape the bounds, weight and sphere code read. Both spline
// shapes give Shape::Spline (ResolvedModifier::SplineFillInterior keeps the difference); Global gives
// Rectangle with ResolvedModifier::GlobalScope set, so the Stamp basis reads the authored half-extents.
Components::TerrainModifierShape VolumeShapeToModifierShape(Components::TerrainVolumeShape shape);

// Writes the footprint fields of a volume into `mod`: shape, spline fill, global scope, priority,
// position, yaw, radius, half-extents, both falloffs, weight and station spacing. Sets Enabled.
void SetVolumeFootprint(ResolvedModifier& mod, const Components::TerrainModifierVolume& volume,
                        const Components::WorldTransform& xf);

// Writes the footprint fields of a zone into `mod`: a rectangle of half-extents `extentX` by
// `extentZ` times the transform's XZ scale, turned by its yaw, with `falloff` and `priority`.
// Sets Enabled.
void SetZoneFootprint(ResolvedModifier& mod, const Components::WorldTransform& xf, float32 extentX, float32 extentZ,
                      float32 falloff, float32 priority);

// Appends a copy of an entity's spline in the bake frame of `anchor` to `storage` and returns it, or null when the
// spline cannot resolve yet (no data slot, or fewer than two control points). The control points are
// in entity space; the copy is moved by the entity's basis and by `xf.GetPosition() - anchor`, and its cache is built
// again. The anchor 0 gives the copy in world 32 bits.
const Spline::SplineData* AppendWorldSpline(std::deque<Spline::SplineData>& storage, SplineECS::SplineService& service,
                                            const Components::SplineComponent& splineComp,
                                            const Components::WorldTransform& xf,
                                            const Mathematics::WorldPosition& anchor);

// Places the position of `mod` in the bake frame of `anchor`: X and Z are ExactPosition minus the anchor, rounded
// once; Y stays the world Y. Sets FrameAnchorX/Z. Leaves the spline copy and the box as they are.
void SetFootprintFrame(ResolvedModifier& mod, const Mathematics::WorldPosition& anchor);

// True when a sample at the frame values (frameX, frameZ) is inside the near band of its bake frame on both axes
// (kNearOriginFrameMeters, the bound included). There a bake evaluates in the frame's 32 bits.
inline bool InNearBand(float32 frameX, float32 frameZ)
{
    constexpr float32 band = static_cast<float32>(Mathematics::kNearOriginFrameMeters);
    return std::abs(frameX) <= band && std::abs(frameZ) <= band;
}

// True when the frame box [minX, maxX] x [minZ, maxZ] is inside the near band: no sample in it leaves the band.
inline bool BoxInNearBand(float32 minX, float32 minZ, float32 maxX, float32 maxZ)
{
    return InNearBand(minX, minZ) && InNearBand(maxX, maxZ);
}

// True when a lattice that spans (sizeX, sizeZ) meters from (originX, originZ) in its bake frame is inside the near
// band: its bake evaluates every sample at the frame value and reads no exact position. The maker of a lattice's exact
// positions and the compose that reads them apply this one test.
inline bool LatticeInNearBand(float32 originX, float32 originZ, float32 sizeX, float32 sizeZ)
{
    return BoxInNearBand(originX, originZ, originX + sizeX, originZ + sizeZ);
}

// The entry that evaluates one sample, and the sample's position in its frame (outX, outZ). Inside the near band, or
// with no OwnFrame: `mod` at the frame values. Past the band: OwnFrame at (exactX, exactZ) minus its anchor, rounded
// once.
inline const ResolvedModifier& SampleFrameOf(const ResolvedModifier& mod, float32 frameX, float32 frameZ,
                                             float64 exactX, float64 exactZ, float32& outX, float32& outZ)
{
    if (mod.OwnFrame == nullptr || InNearBand(frameX, frameZ))
    {
        outX = frameX;
        outZ = frameZ;
        return mod;
    }
    const ResolvedModifier& own = *mod.OwnFrame;
    outX = static_cast<float32>(exactX - static_cast<float64>(own.FrameAnchorX));
    outZ = static_cast<float32>(exactZ - static_cast<float64>(own.FrameAnchorZ));
    return own;
}

// The XZ box of `mod` in its stack's bake frame, from its shape, position and falloff. A spline shape reads
// ResolvedSpline: set it first; an unresolved spline gives an inverted box that reaches nothing.
// A global modifier gives an infinite box.
void ComputeModifierBounds(ResolvedModifier& mod);

// The XZ box of `mod`, a gathered modifier, in world meters (Y 0). A circle, a rectangle or a zone takes its 32-bit box
// in its own bake frame (FrameAnchor of ExactPosition). A spline or a global modifier takes the gathered 32-bit box,
// and each bound past the near-origin band grows by two 32-bit steps.
Mathematics::WorldBounds ExactModifierBox(const ResolvedModifier& mod);

// `value` moved two 32-bit steps toward `toward`: a bound of a 32-bit box made far from the origin, grown to hold the
// rounding of its sum and of its transform.
float32 GrowByTwoSteps(float32 value, float32 toward);

// True when the XZ box of `mod` overlaps the closed rectangle [minX, maxX] x [minZ, maxZ].
bool ModifierBoundsOverlap(const ResolvedModifier& mod, float32 minX, float32 minZ, float32 maxX, float32 maxZ);

// True when a planet's bake can place the footprint of `mod`: a circle or rectangle volume, or a
// sculpt zone. A spline or global footprint has no place on a sphere. A volume also needs an effect
// with a sphere path (HasSpherePath).
bool IsSphereSupportedFootprint(const ResolvedModifier& mod);

// True when a planet's bake applies an effect of `kind`: a Flatten, a Noise or a Stamp that joins no
// pool. A planet places a volume only when one of its effects has a sphere path.
bool HasSpherePath(ResolvedEffect::Kind kind, bool pooled);

// True when the gather adds `noise` to a volume's stack. A Generated noise is the base relief
// (FindGeneratedNoiseVolume) or nothing.
bool IsStackNoise(const Components::TerrainNoiseEffect& noise);

// True when a volume keeps an effect of `kind`. A Global volume has no footprint, so it refuses a Stamp.
bool VolumeKeepsEffect(ResolvedEffect::Kind kind, bool globalScope);

// The height kinds that can join a pool: the splat kinds and the ground claim carry no blend.
bool IsPoolableKind(ResolvedEffect::Kind kind);

// True when an effect of `kind` that blends with `blend` joins a pool: a poolable kind that blends by Average.
bool JoinsPool(ResolvedEffect::Kind kind, Components::TerrainModifierBlend blend);

// For a band along a spline (an open spline or a closed SplinePath), appends world boxes (Y is world Z) that hold every
// point where `mod` weighs more than zero: one box per stretch with a chord of at most `step`, grown by the larger
// radius, the falloff and `step`. Returns false and appends nothing for other footprints, such as a filled loop.
bool AppendSplineBandBoxes(const ResolvedModifier& mod, float32 step, std::vector<Mathematics::Rect>& boxes);

// Appends the world boxes of the segments of a curve band that a changed control point shapes, before and after. Each
// box grows by the widest radius of either curve: a narrow segment that leaves can give its ground to a wide one. False,
// with nothing appended, when either is no band or the curves differ in type, closing or number of points.
bool AppendChangedBandBoxes(const ResolvedModifier& before, const ResolvedModifier& after, float32 step,
                            std::vector<Mathematics::Rect>& beforeBoxes, std::vector<Mathematics::Rect>& afterBoxes);

// The world box of the texels `texels` of `zone`, whose payload is width x height texels, with their bilinear reach and
// the zone's falloff.
Mathematics::WorldBounds ZoneTexelsBox(const ResolvedModifier& zone, const DirtyRegionLog::Region& texels, uint32 width,
                                       uint32 height);

} // namespace GameEngine::TerrainECS
