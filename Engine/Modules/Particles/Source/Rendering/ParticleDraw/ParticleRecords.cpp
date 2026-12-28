#include "Rendering/ParticleDraw/ParticleRecords.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/VectorOps.h"
#include "Particles/ParticleFlipbook.h"
#include "Particles/ParticleRuntime.h"
#include "Particles/Systems/ParticleSimulationSystem.h"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace GameEngine::Particles
{
namespace
{
using Components::ParticleRenderer;
using Math::Lerp;

// Half the width of a trail whose particle size does not set it: half a particle of size 1.
constexpr float kTrailHalfWidth = 0.5f;
// The shortest trail segment that draws, in meters.
constexpr float kMinimumSegmentLength = 1.0e-5f;
// Shortest tick a motion vector divides by, so a zero-length tick yields no infinite speed.
constexpr float kMinimumTickSeconds = 1.0e-6f;
// The smallest cull radius of a record, in meters.
constexpr float kMinimumRecordRadius = 0.01f;
// The share of a sprite's size and scale that its cull radius takes.
constexpr float kSpriteRadiusScale = 0.8f;

void NormalizeParticleAxis(Mathematics::Vector3& axis)
{
    // Preserve the particle basis fallback for collapsed transforms and trail tangents.
    if (Mathematics::Dot3(&axis.x, &axis.x) <= 1e-12f)
        axis = {0.0f, 1.0f, 0.0f};
    else
        Mathematics::Normalize3(&axis.x);
}

float ParticleAxisLength(const Mathematics::Vector4& axis)
{
    return Mathematics::Vector3{axis.x, axis.y, axis.z}.Length();
}

float ColumnLength(const Mathematics::Matrix4x4& transform, int column)
{
    return Mathematics::Vector3{transform[column][0], transform[column][1], transform[column][2]}.Length();
}

// A direction through the emitter rotation and scale, without its translation.
Mathematics::Vector3 EmitterVector(const Mathematics::Matrix4x4& transform, const Mathematics::Vector3& vector)
{
    const auto rotated = transform.Transform(Mathematics::Vector4(vector, 0.0f));
    return {rotated.x, rotated.y, rotated.z};
}

float TrailPointWidth(const ParticleTrailPoint& point, const ParticleRenderer& renderer, float width)
{
    return std::max(0.0f, renderer.TrailSizeAffectsWidth ? point.Size : kTrailHalfWidth) * width;
}

Mathematics::Vector4 TrailTangent(const ParticleTrailStore& trails, uint32 slot, uint32 index,
                                  const ParticleRenderer& renderer, float width)
{
    const uint32 count = trails.PointCount(slot);
    const auto& before = trails.Point(slot, index ? index - 1 : index);
    const auto& after = trails.Point(slot, std::min(index + 1, count - 1));
    auto tangent = after.Position - before.Position;
    NormalizeParticleAxis(tangent);
    return Mathematics::Vector4(tangent * TrailPointWidth(trails.Point(slot, index), renderer, width), 0.0f);
}

// `alongTrail` is the place of the point between the two ends of its trail, from 0 to 1.
float TrailAlpha(const ParticleTrailStore& trails, uint32 slot, uint32 index, float alongTrail, double elapsed,
                 const ParticleRenderer& renderer)
{
    const float fade = renderer.TrailFadeOverLength ? std::max(0.0f, 1.0f - std::abs(2.0f * alongTrail - 1.0f))
                                                    : trails.PointLife(slot, index, elapsed);
    return trails.Point(slot, index).Color.w * fade * renderer.TrailAlphaPeak;
}

// The trail segment that ends at point `index` of trail `slot`. It draws only when it is long enough.
struct TrailSegment
{
    Mathematics::Vector3 Span{};
    float Length = 0.0f;

    bool Draws() const { return !(Length < kMinimumSegmentLength); }
};

TrailSegment SegmentAt(const ParticleTrailStore& trails, uint32 slot, uint32 index)
{
    TrailSegment segment;
    segment.Span = trails.Point(slot, index).Position - trails.Point(slot, index - 1).Position;
    segment.Length = std::sqrt(Mathematics::Dot3(&segment.Span.x, &segment.Span.x));
    return segment;
}

bool DrawsTrails(const ParticleRuntime& simulation, const ParticleDrawSource& source)
{
    return simulation.Trails().ActiveCount() > 0 && source.SpriteMesh.IsValid();
}

bool DrawsParticles(const ParticleDrawSource& source)
{
    return !source.Renderer.TrailOnly && source.Meshes[0].IsValid();
}

// The vertex stage stretches a mesh along its up axis by the velocity for every alignment but WorldOriented
// (particle_vertex.glsl), so the stretch scales with the mesh's extent.
bool StretchesMeshes(const ParticleRenderer& renderer)
{
    return renderer.Billboard != Components::ParticleBillboard::WorldOriented;
}

// Writes one record for each particle and mesh of the emitter.
void WriteParticles(const ParticleEmitterState& state, const ParticleDrawSource& source, uint32 emitterIndex,
                    ParticleRecordRange& range)
{
    const ParticleRuntime& simulation = state.Simulation;
    const ParticleRenderer& renderer = source.Renderer;
    // The emitter's transform and every simulated position are local to its sector.
    const Mathematics::Matrix4x4& emitterTransform = state.Transform;
    const PackedSector sector(state.Sector);
    const bool local = state.Emitter.LocalSpace;
    const auto& channels = simulation.Channels();
    const float interpolation = simulation.Interpolation();
    const auto ages = channels.Ages();
    const auto previousAges = channels.Get<float>(ParticleChannel::PreviousAge);
    const auto lifetimes = channels.Lifetimes();
    const auto positions = channels.Positions();
    const auto previousPositions = channels.Get<Mathematics::Vector3>(ParticleChannel::PreviousPosition);
    const auto velocities = channels.Velocities();
    const auto sizes = channels.Sizes();
    const auto previousSizes = channels.Get<float>(ParticleChannel::PreviousSize);
    const auto scales = channels.Scales();
    const auto previousScales = channels.Get<Mathematics::Vector3>(ParticleChannel::PreviousScale);
    const auto colors = channels.Colors();
    const auto previousColors = channels.Get<Mathematics::Vector4>(ParticleChannel::PreviousColor);
    const auto rotations = channels.Rotations();
    const auto previousRotations = channels.Get<float>(ParticleChannel::PreviousRotation);
    const auto animationSpeeds = channels.Get<float>(ParticleChannel::AnimationSpeed);
    const auto animationOffsets = channels.Get<float>(ParticleChannel::AnimationOffset);
    const auto spawns = channels.SpawnIndices();
    const uint32 metadata = static_cast<uint32>(renderer.Billboard) |
                            (source.Sprite ? kParticleSpriteGeometry : kParticleMeshGeometry) << kParticleGeometryShift;
    const bool stretchesMeshes = StretchesMeshes(renderer);
    // The emitter supplies one basis. Only the interpolated scale varies by particle.
    Mathematics::Vector3 basis[3]{};
    for (int axis = 0; axis < 3; ++axis)
    {
        const auto& column = emitterTransform[axis];
        basis[axis] = {column.x, column.y, column.z};
        if (!renderer.InheritScale)
            NormalizeParticleAxis(basis[axis]);
    }
    for (uint32 index = 0; index < channels.Count() && !range.IsFull(); ++index)
    {
        ParticleRenderData data;
        const Mathematics::Vector3 simulated = simulation.InterpolatedPosition(index);
        const Mathematics::Vector3 position = local ? emitterTransform.TransformPoint(simulated) : simulated;
        const float age = Lerp(previousAges[index], ages[index], interpolation);
        const float size = Lerp(previousSizes[index], sizes[index], interpolation);
        data.PositionSize = {position.x, position.y, position.z, size};
        const Mathematics::Vector3 velocity = local ? EmitterVector(emitterTransform, velocities[index]) : velocities[index];
        data.VelocityAngle = {velocity.x, velocity.y, velocity.z, Lerp(previousRotations[index], rotations[index], interpolation)};
        data.Color = Mathematics::Vector4(glm::mix(static_cast<glm::vec4>(previousColors[index]),
                                                   static_cast<glm::vec4>(colors[index]), interpolation));
        data.AxisZ[3] = static_cast<float>(spawns[index] % std::max(1u, state.Emitter.Amount));
        data.Animation[0] = age;
        data.Animation[3] = static_cast<float>((spawns[index] * 747796405u) & 0xFFFFFFu) / 16777216.0f;
        data.Animation[2] = std::max(0.0f, renderer.VelocityStretch);
        data.Animation[1] = FlipbookFrame(renderer, age, lifetimes[index], animationSpeeds[index], animationOffsets[index]);
        data.Metadata = {source.MaterialIndex, metadata, sector.Word0, sector.Word1};
        const Mathematics::Vector3 scale = previousScales[index] + (scales[index] - previousScales[index]) * interpolation;
        for (int axis = 0; axis < 3; ++axis)
        {
            data.AxisX[axis] = basis[0][axis] * scale.x;
            data.AxisY[axis] = basis[1][axis] * scale.y;
            data.AxisZ[axis] = basis[2][axis] * scale.z;
        }
        // Noise and other position processors move particles without changing physical velocity;
        // velocity-facing meshes follow the actual displacement.
        if (renderer.Billboard == Components::ParticleBillboard::ZAlongVelocity)
        {
            const Mathematics::Vector3 motion = (positions[index] - previousPositions[index]) /
                                                std::max(simulation.LastTickSeconds(), kMinimumTickSeconds);
            data.VelocityAngle = Mathematics::Vector4(local ? EmitterVector(emitterTransform, motion) : motion,
                                                      data.VelocityAngle.w);
        }
        const float speed = std::sqrt(Mathematics::Dot3(&data.VelocityAngle.x, &data.VelocityAngle.x));
        const float spriteScale = std::max(ParticleAxisLength(data.AxisX), ParticleAxisLength(data.AxisY));
        const float stretch = speed * data.Animation[2];
        const float radius = std::max(kMinimumRecordRadius, std::abs(size) * spriteScale * kSpriteRadiusScale + stretch);
        // A mesh vertex moves by at most its extent times the sum of the stretched axis lengths, plus the flap.
        const float meshScale = source.Sprite
                                    ? 0.0f
                                    : std::abs(size) * (ParticleAxisLength(data.AxisX) + ParticleAxisLength(data.AxisY) +
                                                        ParticleAxisLength(data.AxisZ)) +
                                          (stretchesMeshes ? stretch : 0.0f);
        const ParticleDrawTie tie{.Emitter = state.Entity.Bits(),
                                  .Order = renderer.DrawOrder,
                                  .Age = Math::Clamp01(age / std::max(lifetimes[index], 0.001f)),
                                  .SpawnIndex = spawns[index]};
        // Each mesh of the particle draws a copy of the record.
        for (uint32 mesh = 0; mesh < source.MeshCount && !range.IsFull(); ++mesh)
        {
            range.Records[range.Written] = data;
            range.Items[range.Written] = {
                .Mesh = source.Meshes[mesh],
                .Emitter = emitterIndex,
                .Radius = source.Sprite ? radius : std::max(radius, source.MeshExtents[mesh] * meshScale + source.FlutterReach)};
            range.Ties[range.Written] = tie;
            ++range.Written;
        }
    }
}

// Writes one record for each trail segment of the emitter that is long enough to draw.
void WriteTrails(const ParticleEmitterState& state, const ParticleDrawSource& source, uint32 emitterIndex,
                 ParticleRecordRange& range)
{
    const ParticleRuntime& simulation = state.Simulation;
    const ParticleRenderer& renderer = source.Renderer;
    const ParticleTrailStore& trails = simulation.Trails();
    // Trail points are recorded relative to the corner of the emitter's sector.
    const PackedSector sector(state.Sector);
    for (uint32 slot = 0; slot < trails.SlotCount(); ++slot)
    {
        const uint32 count = trails.PointCount(slot);
        if (!trails.IsActive(slot) || count < 2)
            continue;
        const uint32 id = trails.ParticleId(slot);
        const auto& first = trails.Point(slot, 0);
        const auto& last = trails.Point(slot, count - 1);
        const float span = std::max(last.Distance - first.Distance, 0.0001f);
        const float randomWidth = float((id * 1664525u + 1013904223u) & 0xffffu) / 65535.0f;
        const float width = Lerp(renderer.TrailWidthMin, renderer.TrailWidthMax, randomWidth);
        for (uint32 i = 1; i < count && !range.IsFull(); ++i)
        {
            const TrailSegment segment = SegmentAt(trails, slot, i);
            if (!segment.Draws())
                continue;
            const auto& from = trails.Point(slot, i - 1);
            const auto& to = trails.Point(slot, i);
            ParticleRenderData& data = range.Records[range.Written] = {};
            for (int a = 0; a < 3; ++a)
                data.PositionSize[a] = (from.Position[a] + to.Position[a]) * 0.5f;
            data.VelocityAngle = Mathematics::Vector4(segment.Span, 0.0f);
            data.PositionSize[3] = 1.0f;
            data.Animation[3] = segment.Length;
            const float t0 = (from.Distance - first.Distance) / span;
            const float t1 = (to.Distance - first.Distance) / span;
            data.AxisX = TrailTangent(trails, slot, i - 1, renderer, width);
            data.AxisY = TrailTangent(trails, slot, i, renderer, width);
            data.AxisX.w = TrailAlpha(trails, slot, i - 1, t0, simulation.Elapsed(), renderer);
            data.AxisY.w = TrailAlpha(trails, slot, i, t1, simulation.Elapsed(), renderer);
            const Mathematics::Vector4 white{1, 1, 1, 1};
            const auto& fromColor = renderer.TrailInheritColor ? from.Color : white;
            const auto& toColor = renderer.TrailInheritColor ? to.Color : white;
            for (int a = 0; a < 3; ++a)
                data.Color[a] = (fromColor[a] + toColor[a]) * 0.5f;
            data.Color[3] = 1.0f;
            data.Animation[0] = (renderer.TrailTextureTile ? from.Distance : t0) * renderer.TrailTextureScaleU;
            data.Animation[1] = (renderer.TrailTextureTile ? to.Distance : t1) * renderer.TrailTextureScaleU;
            data.Animation[2] = renderer.TrailTextureScaleV;
            data.Metadata = {source.MaterialIndex, 3u | kParticleRibbonGeometry << kParticleGeometryShift, sector.Word0,
                             sector.Word1};
            range.Items[range.Written] = {
                .Mesh = source.SpriteMesh,
                .Emitter = emitterIndex,
                .Radius = segment.Length * 0.5f +
                          std::max(TrailPointWidth(from, renderer, width), TrailPointWidth(to, renderer, width))};
            range.Ties[range.Written] = {
                .Emitter = state.Entity.Bits(), .Order = renderer.DrawOrder, .Age = t1, .SpawnIndex = id};
            ++range.Written;
        }
    }
}

} // namespace

void ParticleKeptRecords::CopyTo(ParticleRecordRange& range, uint32 emitterIndex) const
{
    std::copy(Records.begin(), Records.end(), range.Records.begin());
    std::copy(Items.begin(), Items.end(), range.Items.begin());
    std::copy(Ties.begin(), Ties.end(), range.Ties.begin());
    for (ParticleDrawItem& item : range.Items)
        item.Emitter = emitterIndex;
    range.Written = static_cast<uint32>(range.Records.size());
}

void ParticleKeptRecords::Keep(const Inputs& builtFrom, const ParticleRecordRange& range)
{
    BuiltFrom = builtFrom;
    Records.assign(range.Records.begin(), range.Records.end());
    Items.assign(range.Items.begin(), range.Items.end());
    Ties.assign(range.Ties.begin(), range.Ties.end());
}

uint32 CountRecords(const ParticleEmitterState& state, const ParticleDrawSource& source)
{
    const ParticleRuntime& simulation = state.Simulation;
    uint32 count = DrawsParticles(source) ? simulation.Count() * source.MeshCount : 0u;
    if (!DrawsTrails(simulation, source))
        return count;
    const ParticleTrailStore& trails = simulation.Trails();
    for (uint32 slot = 0; slot < trails.SlotCount(); ++slot)
        for (uint32 index = 1; trails.IsActive(slot) && index < trails.PointCount(slot); ++index)
            count += SegmentAt(trails, slot, index).Draws() ? 1u : 0u;
    return count;
}

void WriteRecords(const ParticleEmitterState& state, const ParticleDrawSource& source, uint32 emitterIndex,
                  ParticleRecordRange& range)
{
    if (DrawsParticles(source))
        WriteParticles(state, source, emitterIndex, range);
    if (DrawsTrails(state.Simulation, source))
        WriteTrails(state, source, emitterIndex, range);
    assert(range.IsFull() && "CountRecords and WriteRecords agree on the records of an emitter");
}

// Each term bounds the same term of the record radius in WriteParticles and WriteTrails.
float RecordReach(const ParticleEmitterState& state, const ParticleDrawSource& source)
{
    const ParticleRenderer& renderer = source.Renderer;
    const ParticleEmitterReach& reach = state.Reach;
    const ParticleRuntime& simulation = state.Simulation;
    const Mathematics::Matrix4x4& transform = state.Transform;
    float radius = 0.0f;
    if (simulation.Count() > 0 && !renderer.TrailOnly)
    {
        const float meshExtent =
            *std::max_element(source.MeshExtents.begin(), source.MeshExtents.begin() + source.MeshCount);
        const float columnX = ColumnLength(transform, 0);
        const float columnY = ColumnLength(transform, 1);
        const float columnZ = ColumnLength(transform, 2);
        // The record axes: the emitter's columns, or unit axes when the renderer does not inherit its scale.
        const float axisX = renderer.InheritScale ? columnX : 1.0f;
        const float axisY = renderer.InheritScale ? columnY : 1.0f;
        const float axisZ = renderer.InheritScale ? columnZ : 1.0f;
        // A local vector grows by at most the Frobenius norm of the emitter's rotation and scale.
        const float spread =
            state.Emitter.LocalSpace ? std::sqrt(columnX * columnX + columnY * columnY + columnZ * columnZ) : 1.0f;
        const float speed = spread * (renderer.Billboard == Components::ParticleBillboard::ZAlongVelocity
                                          ? reach.Step / std::max(simulation.LastTickSeconds(), kMinimumTickSeconds)
                                          : reach.Speed);
        const float stretch = speed * std::max(0.0f, renderer.VelocityStretch);
        const float sprite =
            std::max(kMinimumRecordRadius, reach.Size * std::max(axisX, axisY) * reach.Scale * kSpriteRadiusScale + stretch);
        const float mesh =
            meshExtent * (reach.Size * (axisX + axisY + axisZ) * reach.Scale + (StretchesMeshes(renderer) ? stretch : 0.0f)) +
            source.FlutterReach;
        radius = spread * reach.Distance + std::max(sprite, mesh);
    }
    if (simulation.Trails().ActiveCount() > 0)
    {
        const float width = std::max(std::abs(renderer.TrailWidthMin), std::abs(renderer.TrailWidthMax)) *
                            (renderer.TrailSizeAffectsWidth ? reach.TrailSize : kTrailHalfWidth);
        radius = std::max(radius, reach.TrailDistance + width);
    }
    return radius;
}

} // namespace GameEngine::Particles
