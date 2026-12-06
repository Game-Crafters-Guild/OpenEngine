#include "Engine/Rendering/ShadowCasterChanges.h"

#include "Core/CpuProfiler.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/ShadowCasterChangeStage.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <cassert>
#include <cstring>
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

ShadowCasterChangeSphere EnclosingCasterSphere(const Rendering::GPUInstance& previous,
                                               const Rendering::GPUInstance& current, float boundsScale,
                                               std::span<const float> deformationMargins)
{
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
                    boundsScale * std::max(DeformedCullRadius(previous, deformationMargins),
                                           DeformedCullRadius(current, deformationMargins));
    sphere.Class = ChangedCasterClass(previous, current);
    return sphere;
}

namespace
{
// True when two rows put a caster at the same place with the same bounds and casting state.
bool SameCasterRow(const Rendering::GPUInstance& a, const Rendering::GPUInstance& b)
{
    return std::memcmp(a.transform.Data(), b.transform.Data(), sizeof(float) * 16) == 0 &&
           a.boundingCenter.x == b.boundingCenter.x && a.boundingCenter.y == b.boundingCenter.y &&
           a.boundingCenter.z == b.boundingCenter.z && a.boundingRadius == b.boundingRadius &&
           a.sectorPacked[0] == b.sectorPacked[0] && a.sectorPacked[1] == b.sectorPacked[1] &&
           a.meshIndex == b.meshIndex && a.materialIndex == b.materialIndex && a.flags == b.flags;
}
} // namespace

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
    changes.push_back(EnclosingCasterSphere(from, current, 1.0f, deformationMargins));
}

ShadowCasterChanges::WorldAdvance& ShadowCasterChanges::Open(uint64 worldId)
{
    WorldAdvance& changes = m_Worlds.GetOrInsert(worldId);
    if (!changes.Open || changes.Read)
    {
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

void ShadowCasterChanges::AddChange(uint64 worldId,
                                    std::span<const ShadowCasterChangeSphere> changedCasterSpheres,
                                    ShadowCasterChangeScope scope)
{
    assert(scope == ShadowCasterChangeScope::Bounded || changedCasterSpheres.empty());
    WorldAdvance& changes = Open(worldId);
    if (scope == ShadowCasterChangeScope::Unbounded)
        changes.Unbounded = changes.StaticUnbounded = true;
    else if (scope == ShadowCasterChangeScope::DynamicUnbounded)
        changes.Unbounded = true;
    else if (scope == ShadowCasterChangeScope::VertexDeformation)
        changes.VertexDeformation = true;
    for (const ShadowCasterChangeSphere& sphere : changedCasterSpheres)
    {
        if (changes.StaticUnbounded)
            break;
        if (sphere.Class == ShadowCasterClass::Static)
        {
            if (++changes.StaticSpheres > kMaxSpheresPerClass)
                changes.Unbounded = changes.StaticUnbounded = true;
        }
        else if (changes.Unbounded || ++changes.DynamicSpheres > kMaxSpheresPerClass)
        {
            changes.Unbounded = true;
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
    WorldAdvance* changes = m_Worlds.Find(worldId);
    if (!changes || !changes->Open || changes->Read || !changes->SkinPoseUnattributed)
        return;
    changes->SkinPoseUnattributed = false;
    AddChange(worldId, posedCasterSpheres, ShadowCasterChangeScope::Bounded);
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
        changes.Open = false;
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
