#include "Rendering/ParticleDraw/ParticleDrawBuild.h"

#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Interpolation.h"
#include "Memory/ScratchScope.h"
#include "ParticleWorkSplit.h"
#include "Particles/ParticleRuntime.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Particles
{
namespace
{
using Components::ParticleRenderer;
using Engine::Renderer::ExtractedLight;

// The most particle point lights of one frame.
constexpr size_t kMaxParticleLights = 64u;
// The relative margin an emitter's cull sphere gets for the fp32 rounding of its records' positions.
constexpr float kReachSlack = 1.0e-5f;
// A worker joins for each of this many units of work: less work than this is done before a worker is awake.
constexpr uint64 kTrailPointsPerHelper = 8192;
constexpr uint64 kRecordsPerHelper = 256;
constexpr uint64 kSortedRecordsPerHelper = 1024;

template <typename T>
void GrowTo(std::vector<T>& values, size_t count)
{
    if (values.size() < count)
        values.resize(count);
}

// Runs `unit` for each index below `count` on the calling thread, and on one worker of `pool` for each `workPerHelper`
// of `work`.
template <typename Unit>
void ForEachUnit(JobSystem::WorkStealingThreadPool* pool, size_t count, uint64 work, uint64 workPerHelper, Unit&& unit)
{
    JobSystem::ParallelForOptions options;
    options.Helpers = HelpersFor(pool, work, workPerHelper);
    JobSystem::ParallelFor(pool, count, unit, options);
}

ParticleKeptRecords::Pose PoseOf(const ParticleEmitterState& state)
{
    return {state.Simulation.Elapsed(), state.Simulation.Interpolation(), state.Sector, state.Transform};
}

ParticleKeptRecords::Inputs InputsOf(const ParticleEmitterState& state, const ParticleDrawSource& source)
{
    return {.Stack = state.Simulation.Stack(),
            .Revision = state.Simulation.Revision(),
            .At = PoseOf(state),
            .Amount = state.Emitter.Amount,
            .LocalSpace = state.Emitter.LocalSpace,
            .Source = source};
}

Mathematics::Vector3 PositionOf(const Mathematics::Matrix4x4& transform)
{
    return {transform[3][0], transform[3][1], transform[3][2]};
}

// Whether a view of the frame can draw a record of the emitter: one sphere test for each view whose
// layers it shares. The sphere around the emitter's position holds every record's cull sphere.
bool AnyViewSees(std::span<const ParticleDrawView> views, const ParticleEmitterState& state,
                 Rendering::RenderLayerMask layers, float radius)
{
    const Mathematics::Vector3 position = PositionOf(state.Transform);
    const PackedSector sector(state.Sector);
    for (const ParticleDrawView& view : views)
    {
        if (!layers.Intersects(view.Layers))
            continue;
        const Mathematics::Vector3 center = sector.RelativeTo(view.Sector, position);
        // Covers the fp32 rounding of the record positions and the reach, which scales with the coordinates.
        const float slack = kReachSlack * (center.Length() + position.Length() + radius);
        if (Rendering::TestSphereFrustum(center, radius + slack, view.Planes.data()))
            return true;
    }
    return false;
}

// Whether the view's distance thinning hides particle `spawnIndex` of `emitter` at `position`, in the view's frame.
bool ThinsOut(const ParticleRenderer& renderer, const Mathematics::Vector3& position, const Mathematics::Vector3& eye,
              uint32 spawnIndex, ECS::EntityHandle emitter)
{
    if (!(renderer.ThinningEnd > renderer.ThinningStart))
        return false;
    const float dx = position.x - eye.x, dy = position.y - eye.y, dz = position.z - eye.z;
    const float fraction = Math::Clamp01((renderer.ThinningEnd - std::sqrt(dx * dx + dy * dy + dz * dz)) /
                                         (renderer.ThinningEnd - renderer.ThinningStart));
    uint32 hash = spawnIndex * 747796405u + emitter.Index * 2891336453u;
    hash = (hash ^ (hash >> 16)) * 2246822519u;
    return static_cast<float>(hash & 0xFFFFFFu) / 16777216.0f >= fraction;
}

} // namespace

void ParticleDrawBuild::Clear()
{
    m_RecordCount = 0;
    m_Lights.clear();
    m_Counts = {};
}

void ParticleDrawBuild::Build(const ParticleDrawFrame& frame, JobSystem::WorkStealingThreadPool* pool)
{
    Clear();
    const size_t emitterCount = frame.Emitters.size();
    m_Plans.resize(emitterCount);
    // The trails are the only part of a measure that grows with the particles.
    uint64 trailPoints = 0;
    for (const ParticleDrawEmitter& emitter : frame.Emitters)
        trailPoints += uint64{emitter.State->Simulation.Trails().ActiveCount()} * emitter.State->Simulation.Trails().PointsPerTrail();
    ForEachUnit(pool, emitterCount, trailPoints, kTrailPointsPerHelper,
                [this, &frame](size_t emitter) { m_Plans[emitter] = MeasureEmitter(frame, frame.Emitters[emitter]); });
    PlaceRecords(frame);
    GrowTo(m_Records, m_RecordCount);
    GrowTo(m_Items, m_RecordCount);
    GrowTo(m_Ties, m_RecordCount);
    GrowTo(m_Views, frame.Views.size());
    for (size_t view = 0; view < frame.Views.size(); ++view)
    {
        GrowTo(m_Views[view].Visible, m_RecordCount);
        GrowTo(m_Views[view].SortScratch, m_RecordCount);
        m_Views[view].VisibleOf.assign(emitterCount, 0u);
    }

    Memory::ScratchScope scratch;
    const std::span<uint32> order = scratch.AllocateArrayForOverwrite<uint32>(emitterCount);
    OrderByFallingWork(order, [this](uint32 emitter) { return m_Plans[emitter].Count; });
    ForEachUnit(pool, emitterCount, m_RecordCount, kRecordsPerHelper,
                [this, &frame, order](size_t unit) { BuildEmitter(frame, order[unit]); });
    if (m_RecordCount == 0)
        return;
    ForEachUnit(pool, frame.Views.size(), m_RecordCount, kSortedRecordsPerHelper,
                [this, &frame](size_t view) { FinishView(frame, static_cast<uint32>(view)); });
    CountViews(frame);
}

ParticleDrawBuild::EmitterPlan ParticleDrawBuild::MeasureEmitter(const ParticleDrawFrame& frame,
                                                                 const ParticleDrawEmitter& emitter)
{
    const ParticleEmitterState& state = *emitter.State;
    const ParticleDrawSource& source = emitter.Source;
    ParticleKeptRecords& kept = *emitter.Kept;
    EmitterPlan plan;
    const ParticleKeptRecords::Pose pose = PoseOf(state);
    plan.Moving = !(kept.LastPose == pose);
    kept.LastPose = pose;
    plan.Built = source.Material &&
                 AnyViewSees(frame.Views, state, source.Renderer.RenderLayers, RecordReach(state, source));
    if (!plan.Built)
        return plan;
    plan.MatchesKept = !kept.Records.empty() && kept.BuiltFrom == InputsOf(state, source);
    plan.Count = plan.MatchesKept ? static_cast<uint32>(kept.Records.size()) : CountRecords(state, source);
    return plan;
}

// Gives each emitter its range of records, in emitter order up to the record budget, and collects the lights.
void ParticleDrawBuild::PlaceRecords(const ParticleDrawFrame& frame)
{
    for (size_t index = 0; index < m_Plans.size(); ++index)
    {
        if (frame.Emitters[index].Source.Material)
            CollectLights(*frame.Emitters[index].State);
        EmitterPlan& plan = m_Plans[index];
        const uint32 count = std::min(plan.Count, frame.RecordBudget - m_RecordCount);
        plan.CopiesKept = plan.MatchesKept && count == plan.Count;
        plan.First = m_RecordCount;
        plan.Count = count;
        m_RecordCount += count;
        m_Counts.EmittersBuilt += plan.Built ? 1u : 0u;
        m_Counts.RecordsKept += plan.CopiesKept ? count : 0u;
    }
}

// Adds a point light for each lit particle of the emitter, up to the frame's light limit.
void ParticleDrawBuild::CollectLights(const ParticleEmitterState& state)
{
    const auto& channels = state.Simulation.Channels();
    if (!channels.Has(ParticleChannel::LightIntensity))
        return;
    const auto intensities = channels.Get<float>(ParticleChannel::LightIntensity);
    const auto ranges = channels.Get<float>(ParticleChannel::LightRange);
    const auto colors = channels.Colors();
    const auto spawns = channels.SpawnIndices();
    for (uint32 index = 0; index < channels.Count() && m_Lights.size() < kMaxParticleLights; ++index)
    {
        if (!(intensities[index] > 0) || !(ranges[index] > 0))
            continue;
        const Mathematics::Vector3 simulated = state.Simulation.InterpolatedPosition(index);
        ExtractedLight& light = m_Lights.emplace_back();
        light.type = Components::LightType::Point;
        light.positionWS = Mathematics::WorldPosition::FromSector(
            state.Sector, state.Emitter.LocalSpace ? state.Transform.TransformPoint(simulated) : simulated);
        light.range = ranges[index];
        light.intensity = intensities[index];
        for (int channel = 0; channel < 3; ++channel)
            light.color[channel] = std::max(0.f, colors[index][channel]);
        light.castsShadows = 0;
        light.SortId = Hashing::HashCombine(state.Entity.Bits(), spawns[index]);
    }
}

// Fills the emitter's range of records, or copies the kept ones into it, and finds the ones that each view draws.
void ParticleDrawBuild::BuildEmitter(const ParticleDrawFrame& frame, uint32 emitterIndex)
{
    const EmitterPlan& plan = m_Plans[emitterIndex];
    if (!plan.Built)
        return;
    const ParticleDrawEmitter& emitter = frame.Emitters[emitterIndex];
    const ParticleEmitterState& state = *emitter.State;
    ParticleRecordRange range{.Records = std::span(m_Records).subspan(plan.First, plan.Count),
                              .Items = std::span(m_Items).subspan(plan.First, plan.Count),
                              .Ties = std::span(m_Ties).subspan(plan.First, plan.Count)};
    if (plan.CopiesKept)
        emitter.Kept->CopyTo(range, emitterIndex);
    else
    {
        WriteRecords(state, emitter.Source, emitterIndex, range);
        // A frame whose particles did not move keeps what it built, unless the record budget cut it short.
        if (!plan.Moving && plan.First + plan.Count < frame.RecordBudget)
            emitter.Kept->Keep(InputsOf(state, emitter.Source), range);
    }
    for (uint32 view = 0; view < frame.Views.size(); ++view)
        CullEmitter(frame, emitterIndex, view);
}

// Writes the records of the emitter that the view draws, and their depths, at the start of the emitter's range.
void ParticleDrawBuild::CullEmitter(const ParticleDrawFrame& frame, uint32 emitterIndex, uint32 viewIndex)
{
    const ParticleDrawView& view = frame.Views[viewIndex];
    const ParticleRenderer& renderer = frame.Emitters[emitterIndex].Source.Renderer;
    if (!renderer.RenderLayers.Intersects(view.Layers))
        return;
    const EmitterPlan& plan = m_Plans[emitterIndex];
    const ParticleEmitterState& state = *frame.Emitters[emitterIndex].State;
    const PackedSector sector(state.Sector);
    const bool depthOrder = renderer.DrawOrder == Components::ParticleDrawOrder::ViewDepth;
    const float emitterDepth = ViewDepth(view.ViewRel, sector.RelativeTo(view.Sector, PositionOf(state.Transform)));
    KeyedIndex* const visible = m_Views[viewIndex].Visible.data() + plan.First;
    uint32 count = 0;
    for (uint32 record = plan.First; record < plan.First + plan.Count; ++record)
    {
        const Mathematics::Vector4& positionSize = m_Records[record].PositionSize;
        const Mathematics::Vector3 position = sector.RelativeTo(view.Sector, {positionSize.x, positionSize.y, positionSize.z});
        if (!Rendering::TestSphereFrustum(position, m_Items[record].Radius, view.Planes.data()) ||
            ThinsOut(renderer, position, view.Eye, m_Ties[record].SpawnIndex, state.Entity))
            continue;
        const float depth = depthOrder ? ViewDepth(view.ViewRel, position) : emitterDepth;
        if (std::isfinite(depth))
            visible[count++] = {.Key = DrawDepthKey(depth), .Index = record};
    }
    m_Views[viewIndex].VisibleOf[emitterIndex] = count;
}

// Sorts the records of the view and groups them into draws.
void ParticleDrawBuild::FinishView(const ParticleDrawFrame& frame, uint32 viewIndex)
{
    const ParticleDrawView& view = frame.Views[viewIndex];
    ViewWork& work = m_Views[viewIndex];
    ViewDraws& draws = work.Draws;
    draws.SeesMotion = false;
    uint32 count = 0;
    for (size_t emitter = 0; emitter < m_Plans.size(); ++emitter)
    {
        const uint32 visible = work.VisibleOf[emitter];
        if (visible == 0)
            continue;
        // The records of the first emitters stay in place while the view draws all of them.
        const auto first = work.Visible.begin() + m_Plans[emitter].First;
        if (count != m_Plans[emitter].First)
            std::copy(first, first + visible, work.Visible.begin() + count);
        count += visible;
        draws.SeesMotion = draws.SeesMotion || m_Plans[emitter].Moving;
    }
    draws.Order.clear();
    draws.Records.clear();
    work.SortCompares = 0;
    if (count == 0)
        return;
    const std::span<KeyedIndex> sorted = std::span(work.Visible).first(count);
    work.SortCompares = SortRecords(sorted, work.SortScratch, m_Ties);
    work.RunKeys.clear();
    for (const KeyedIndex& record : sorted)
    {
        const ParticleDrawItem& item = m_Items[record.Index];
        work.RunKeys.push_back({.Mesh = item.Mesh.id, .Class = frame.Emitters[item.Emitter].DrawClass});
    }
    draws.Runs.Build(work.RunKeys, [this, sorted, &view](uint32 position)
                     { return RecordScreenRect(sorted[position].Index, view); });
    for (const uint32 position : draws.Runs.Order())
        draws.Order.push_back(sorted[position].Index);
    if (frame.ViewsReadOwnRecords)
        for (const uint32 record : draws.Order)
            draws.Records.push_back(m_Records[record]);
}

// The screen rectangle of the record in the view. The record's cull sphere bounds its geometry, as the view's frustum
// test trusts.
Mathematics::Rect ParticleDrawBuild::RecordScreenRect(uint32 record, const ParticleDrawView& view) const
{
    const ParticleRenderData& data = m_Records[record];
    const Mathematics::Vector3 center = Rendering::SectorLocalPointRelativeTo(
        {data.PositionSize.x, data.PositionSize.y, data.PositionSize.z}, data.Metadata[2], data.Metadata[3], view.Sector);
    return SphereScreenRect(view.ViewProjRel, center, m_Items[record].Radius, view.RectMargin);
}

// Sums what the views drew.
void ParticleDrawBuild::CountViews(const ParticleDrawFrame& frame)
{
    const std::span<const ViewWork> views = std::span(m_Views).first(frame.Views.size());
    m_Counts.ViewsCulled = static_cast<uint32>(views.size());
    for (const ViewWork& view : views)
    {
        m_Counts.SortCompares += view.SortCompares;
        if (view.Draws.Order.empty())
            continue;
        m_Counts.RecordsDrawn += static_cast<uint32>(view.Draws.Order.size());
        m_Counts.RegroupLookups += view.Draws.Runs.Lookups();
    }
    for (size_t emitter = 0; emitter < m_Plans.size(); ++emitter)
        m_Counts.EmittersDrawn += std::any_of(views.begin(), views.end(), [emitter](const ViewWork& view)
                                              { return view.VisibleOf[emitter] > 0; })
                                      ? 1u
                                      : 0u;
}

} // namespace GameEngine::Particles
