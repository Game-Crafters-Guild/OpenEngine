#include "Engine/Rendering/ShadowCasterChanges.h"

#include "Core/CpuProfiler.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/ShadowCasterChangeStage.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer
{

ShadowCasterClass ChangedCasterClass(const Rendering::GPUInstance& previous,
                                     const Rendering::GPUInstance& current)
{
    return Rendering::IsStaticShadowCaster(previous.flags) || Rendering::IsStaticShadowCaster(current.flags)
               ? ShadowCasterClass::Static
               : ShadowCasterClass::Dynamic;
}

namespace
{
bool SameXyz(const Mathematics::Vector4& a, const Mathematics::Vector4& b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

// True when the rows can differ only in their placement: the transform, its normal matrix, the sector and the bounds.
bool SameCasterOutsidePlacement(const Rendering::GPUInstance& a, const Rendering::GPUInstance& b)
{
    return a.meshIndex == b.meshIndex && a.materialIndex == b.materialIndex && a.flags == b.flags &&
           a.lodBias == b.lodBias && a.skinPaletteOffset == b.skinPaletteOffset &&
           a.renderLayerMask == b.renderLayerMask && SameXyz(a.custom0, b.custom0) && a.custom0.w == b.custom0.w;
}

// The radius of the row's bounds before its transform (WorldInstanceRow scales it by LargestAxisScale).
float RadiusBeforeTransform(const Rendering::GPUInstance& row)
{
    return row.boundingRadius / Rendering::MatrixUtils::LargestAxisScale(row.transform.Data());
}

float CasterDisplacementBound(const Rendering::GPUInstance& previous, const Rendering::GPUInstance& current,
                              const Mathematics::Vector3& previousCenter, const Mathematics::Vector3& currentCenter)
{
    if (!SameCasterOutsidePlacement(previous, current))
        return kUnknownCasterDisplacement;
    // A point p of the bounds moves by (A' - A)(p - c) + (c' - c), with |p - c| <= r.
    float squaredNorm = 0.0f;
    for (int32_t column = 0; column < 3; ++column)
        for (int32_t row = 0; row < 3; ++row)
        {
            const float delta = current.transform[column][row] - previous.transform[column][row];
            squaredNorm += delta * delta;
        }
    const float radius = std::max(RadiusBeforeTransform(previous), RadiusBeforeTransform(current));
    const float bound = (currentCenter - previousCenter).Length() + std::sqrt(squaredNorm) * radius;
    return std::isfinite(bound) ? bound : kUnknownCasterDisplacement;
}
} // namespace

float CasterReachRadius(const Rendering::GPUInstance& row, std::span<const float> deformationMargins)
{
    const float poseSlack = row.skinPaletteOffset != 0u ? Rendering::kCullMarginConservative : 1.0f;
    return DeformedCullRadius(row, deformationMargins) * poseSlack;
}

ShadowCasterChangeSphere EnclosingCasterSphere(const Rendering::GPUInstance& previous,
                                               const Rendering::GPUInstance& current, ShadowCasterChangeSource source,
                                               std::span<const float> deformationMargins)
{
    assert(source != ShadowCasterChangeSource::Count);
    assert((source != ShadowCasterChangeSource::Presence || SameCasterRow(previous, current)) &&
           "a presence change keeps every caster input of its row");
    // The midpoint, half the distance and the larger radius hold both poses, so a caster
    // that leaves a light's range refreshes it once. Centers compose against the current
    // row's sector, so both stay small at any distance.
    Mathematics::Vector3Int sector;
    Rendering::UnpackSector(current.sectorPacked[0], current.sectorPacked[1], sector.x, sector.y, sector.z);
    const Mathematics::Vector3 previousCenter = Rendering::SectorLocalPointRelativeTo(
        previous.boundingCenter, previous.sectorPacked[0], previous.sectorPacked[1], sector);
    const Mathematics::Vector3 currentCenter = Rendering::SectorLocalPointRelativeTo(
        current.boundingCenter, current.sectorPacked[0], current.sectorPacked[1], sector);
    ShadowCasterChangeSphere sphere{};
    sphere.Center = Mathematics::WorldPosition::FromSector(sector, (previousCenter + currentCenter) * 0.5f);
    sphere.Radius = 0.5f * (currentCenter - previousCenter).Length() +
                    std::max(CasterReachRadius(previous, deformationMargins),
                             CasterReachRadius(current, deformationMargins));
    sphere.Class = ChangedCasterClass(previous, current);
    sphere.MayDeform = ((previous.flags | current.flags) & Rendering::kInstanceFlagDepthMaterialDependent) != 0u;
    sphere.Source = source;
    if (source == ShadowCasterChangeSource::Transform)
        sphere.DisplacementBound = CasterDisplacementBound(previous, current, previousCenter, currentCenter);
    return sphere;
}

static_assert(sizeof(Rendering::GPUInstance) == 240,
              "compare the new GPUInstance field in SameCasterRow, or name it as not read by a shadow pass");

bool SameCasterRow(const Rendering::GPUInstance& a, const Rendering::GPUInstance& b)
{
    // The transform comes first: it is the field that a written row changes most often.
    return std::memcmp(a.transform.Data(), b.transform.Data(), sizeof(float) * 16) == 0 &&
           a.sectorPacked[0] == b.sectorPacked[0] && a.sectorPacked[1] == b.sectorPacked[1] &&
           Mathematics::SameVector(a.boundingCenter, b.boundingCenter) && a.boundingRadius == b.boundingRadius &&
           a.meshIndex == b.meshIndex && a.materialIndex == b.materialIndex && a.flags == b.flags &&
           a.lodBias == b.lodBias && a.skinPaletteOffset == b.skinPaletteOffset &&
           a.renderLayerMask == b.renderLayerMask &&
           Mathematics::SameVector(a.normalMatrixCol0, b.normalMatrixCol0) &&
           SameXyz(a.normalMatrixCol1, b.normalMatrixCol1) && a.normalMatrixCol1.w == b.normalMatrixCol1.w &&
           SameXyz(a.normalMatrixCol2, b.normalMatrixCol2) &&
           SameXyz(a.custom0, b.custom0) && a.custom0.w == b.custom0.w;
}

void AppendCasterRowChange(const Rendering::GPUInstance* previous, const Rendering::GPUInstance& current,
                           std::span<const float> deformationMargins,
                           std::vector<ShadowCasterChangeSphere>& changes)
{
    if (previous && SameCasterRow(*previous, current))
        return;
    const Rendering::GPUInstance& from = previous ? *previous : current;
    // A change where neither row casts cannot alter any shadow.
    if (((from.flags | current.flags) & Rendering::kInstanceFlagCastsShadows) == 0u)
        return;
    // Past the compare above, a previous row differs from the current one.
    const ShadowCasterChangeSource source =
        previous ? ShadowCasterChangeSource::Transform : ShadowCasterChangeSource::Presence;
    changes.push_back(EnclosingCasterSphere(from, current, source, deformationMargins));
}

ShadowCasterChanges::WorldAdvance& ShadowCasterChanges::Open(uint64 worldId)
{
    WorldAdvance& changes = m_Worlds.GetOrInsert(worldId);
    if (!changes.Open || changes.Read)
    {
        if (changes.Version == 0)
            changes.Spheres.reserve(kReservedCasterChanges);
        // The stored set explains exactly the advance to `Version`; consumers
        // apply it only across that single step (any gap globalizes there).
        ++changes.Version;
        changes.Open = true;
        changes.Read = false;
        changes.Unbounded = false;
        changes.StaticUnbounded = false;
        changes.VertexDeformation = false;
        changes.StaticSpheres = 0;
        changes.DynamicSpheres = 0;
        changes.SkinPoseUnattributed = false;
        changes.Spheres.clear();
    }
    return changes;
}

namespace
{
// Asserts that no other direct write or join runs while this one does.
class WriterCheck
{
  public:
    explicit WriterCheck(std::atomic<bool>& writing)
        : m_Writing(writing)
    {
        [[maybe_unused]] const bool wasWriting = m_Writing.exchange(true, std::memory_order_acquire);
        assert(!wasWriting && "two writers of the shadow caster changes ran at once");
    }
    ~WriterCheck() { m_Writing.store(false, std::memory_order_release); }
    WriterCheck(const WriterCheck&) = delete;
    WriterCheck& operator=(const WriterCheck&) = delete;

  private:
    std::atomic<bool>& m_Writing;
};
} // namespace

void ShadowCasterChanges::Add(uint64 worldId,
                              std::span<const ShadowCasterChangeSphere> changedCasterSpheres,
                              ShadowCasterChangeScope scope)
{
    const WriterCheck check(m_Writing);
    AddChange(worldId, changedCasterSpheres, scope);
}

void ShadowCasterChanges::MarkOverflow(WorldAdvance& changes, const ShadowCasterChangeSphere& sphere)
{
    const bool isStatic = sphere.Class == ShadowCasterClass::Static;
    const uint32_t classBit = isStatic ? kCasterOverflowStatic : kCasterOverflowDynamic;
    changes.SphereOverflow |= classBit;
    if (!isStatic && sphere.Source == ShadowCasterChangeSource::Pose)
        changes.SphereOverflow |= kCasterOverflowPosed;
    changes.FramesSinceOverflow = 0;
    if ((changes.LoggedOverflow & classBit) != 0u)
        return;
    changes.LoggedOverflow |= classBit;
    Logger::Log::Info("[ShadowCasters] {} caster overflow (>{} changed {} casters this frame) — every cascade and "
                      "point light redraws",
                      isStatic ? "static" : "dynamic", kMaxCasterChangesPerClass, isStatic ? "static" : "dynamic");
}

void ShadowCasterChanges::AddChange(uint64 worldId,
                                    std::span<const ShadowCasterChangeSphere> changedCasterSpheres,
                                    ShadowCasterChangeScope scope)
{
    assert(scope == ShadowCasterChangeScope::Bounded || changedCasterSpheres.empty());
    WorldAdvance& changes = Open(worldId);
    if (scope == ShadowCasterChangeScope::Unbounded)
        changes.Unbounded = changes.StaticUnbounded = true;
    else if (scope == ShadowCasterChangeScope::VertexDeformation)
        changes.VertexDeformation = true;
    for (const ShadowCasterChangeSphere& sphere : changedCasterSpheres)
    {
        if (changes.StaticUnbounded)
            break;
        if (sphere.Class == ShadowCasterClass::Static)
        {
            if (++changes.StaticSpheres > kMaxCasterChangesPerClass)
            {
                changes.Unbounded = changes.StaticUnbounded = true;
                MarkOverflow(changes, sphere);
            }
        }
        else if (changes.Unbounded)
            continue;
        else if (++changes.DynamicSpheres > kMaxCasterChangesPerClass)
        {
            changes.Unbounded = true;
            MarkOverflow(changes, sphere);
            continue;
        }
        changes.Spheres.push_back(sphere);
    }
    // Every consumer refreshes on Unbounded; only static layers still read the
    // static spheres, and nothing reads a sphere once static changes are unbounded.
    if (changes.StaticUnbounded)
        changes.Spheres.clear();
    else if (changes.Unbounded)
        std::erase_if(changes.Spheres, [](const ShadowCasterChangeSphere& sphere)
                      { return sphere.Class == ShadowCasterClass::Dynamic; });
}

void ShadowCasterChanges::AddSkinPoseChange(uint64 worldId)
{
    const WriterCheck check(m_Writing);
    Open(worldId).SkinPoseUnattributed = true;
}

void ShadowCasterChanges::AttributeSkinPoseChange(
    uint64 worldId, std::span<const ShadowCasterChangeSphere> posedCasterSpheres)
{
    const WriterCheck check(m_Writing);
    if (!HasUnnamedSkinPoseChange(worldId))
        return;
    m_Worlds.Find(worldId)->SkinPoseUnattributed = false;
    AddChange(worldId, posedCasterSpheres, ShadowCasterChangeScope::Bounded);
}

bool ShadowCasterChanges::HasUnnamedSkinPoseChange(uint64 worldId) const
{
    const WorldAdvance* changes = m_Worlds.Find(worldId);
    return changes && changes->Open && !changes->Read && changes->SkinPoseUnattributed;
}

uint32_t ShadowCasterChanges::TakeSphereOverflow(uint64 worldId)
{
    const WriterCheck check(m_Writing);
    WorldAdvance* changes = m_Worlds.Find(worldId);
    return changes ? std::exchange(changes->SphereOverflow, 0u) : 0u;
}

ShadowCasterChanges::ShadowCasterChanges() = default;
ShadowCasterChanges::~ShadowCasterChanges() = default;

std::shared_ptr<ShadowCasterChangeStage> ShadowCasterChanges::CreateStage()
{
    const WriterCheck check(m_Writing);
    auto stage = std::make_shared<ShadowCasterChangeStage>();
    m_Stages.push_back(stage);
    return stage;
}

void ShadowCasterChanges::JoinStages()
{
    GE_CPU_PROFILE_SCOPE("ShadowCasterChanges.JoinStages");
    const WriterCheck check(m_Writing);
    // A released stage leaves the list here; a live one is held for the join, so a
    // release at the same time frees it only after the join.
    std::erase_if(m_Stages, [](const std::weak_ptr<ShadowCasterChangeStage>& stage) { return stage.expired(); });
    for (const std::weak_ptr<ShadowCasterChangeStage>& weakStage : m_Stages)
    {
        const std::shared_ptr<ShadowCasterChangeStage> stage = weakStage.lock();
        if (!stage)
            continue;
        assert(!stage->m_Posting.load(std::memory_order_acquire) && "a stage joined while its producer posts");
        // One Add per run of one world keeps the producer's spheres in its own order.
        const auto& staged = stage->m_Spheres;
        for (size_t begin = 0; begin < staged.size();)
        {
            size_t end = begin;
            m_JoinScratch.clear();
            for (; end < staged.size() && staged[end].WorldId == staged[begin].WorldId; ++end)
                m_JoinScratch.push_back(staged[end].Sphere);
            AddChange(staged[begin].WorldId, m_JoinScratch, ShadowCasterChangeScope::Bounded);
            begin = end;
        }
        stage->m_Spheres.clear();
    }
}

bool ShadowCasterChanges::StagedChangeWaits(uint64 worldId) const
{
    return std::any_of(m_Stages.begin(), m_Stages.end(), [worldId](const std::weak_ptr<ShadowCasterChangeStage>& weakStage)
                       {
                           const std::shared_ptr<ShadowCasterChangeStage> stage = weakStage.lock();
                           return stage && std::any_of(stage->m_Spheres.begin(), stage->m_Spheres.end(),
                                                       [worldId](const auto& staged) { return staged.WorldId == worldId; });
                       });
}

void ShadowCasterChanges::CloseAll()
{
    // A frame that joined nothing (no frame build) moves its staged changes into its own advance.
    JoinStages();
    const WriterCheck check(m_Writing);
    for (auto& [worldId, changes] : m_Worlds)
    {
        changes.Open = false;
        // The first close ends the frame of the overflow itself.
        if (++changes.FramesSinceOverflow > kOverflowEpisodeFrames)
            changes.LoggedOverflow = 0;
    }
}

uint64_t ShadowCasterChanges::ReadVersion(uint64 worldId) const
{
    assert(!StagedChangeWaits(worldId) && "join the staged caster changes before a read");
    const WorldAdvance* changes = m_Worlds.Find(worldId);
    if (!changes)
        return 0u;
    changes->Read = true;
    return changes->Version;
}

ShadowCasterChangeSet ShadowCasterChanges::ReadChanges(uint64 worldId) const
{
    assert(!StagedChangeWaits(worldId) && "join the staged caster changes before a read");
    const WorldAdvance* changes = m_Worlds.Find(worldId);
    if (!changes)
        return {};
    changes->Read = true;
    // A skin pose moves only skinned casters, which are dynamic.
    return {changes->Version, changes->Spheres,
            changes->Unbounded || changes->SkinPoseUnattributed, changes->VertexDeformation,
            !changes->StaticUnbounded};
}

uint64_t ShadowCasterChanges::VersionSum() const
{
    uint64_t sum = 0;
    for (const auto& [worldId, changes] : m_Worlds)
        sum += changes.Version;
    return sum;
}

} // namespace GameEngine::Engine::Renderer
