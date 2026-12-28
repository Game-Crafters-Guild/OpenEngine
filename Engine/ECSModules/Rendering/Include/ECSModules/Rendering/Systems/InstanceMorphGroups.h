#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <span>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{

/// The morph parts of each model instance runtime. A morph part is an entity with MorphTargetWeights and no SkeletonRef;
/// its runtime is the runtime of its nearest ancestor that holds a SkeletonRef. AnimationSystem applies the clip of a
/// runtime to its morph parts, because they carry no AnimatorRef of their own.
class InstanceMorphGroups
{
public:
    /// Builds the map again when the count of morph parts, the Parent or SkeletonRef rows, or the runtime create epoch
    /// changed since the last call. With no morph part in `world` it reads no other column.
    void Refresh(ECS::World& world);

    /// The morph parts of `runtimeId`. Empty when the runtime has none.
    std::span<const ECS::EntityHandle> PartsOf(uint32 runtimeId) const;

private:
    void Rebuild(ECS::World& world);

    // Parallel lists, sorted by runtime id: the runtime of each morph part, and the part.
    std::vector<uint32> m_RuntimeIds;
    std::vector<ECS::EntityHandle> m_Parts;
    std::vector<std::pair<uint32, ECS::EntityHandle>> m_Scratch;

    uint64 m_WorldId = 0;
    uint64 m_ResetGeneration = 0;
    bool m_Valid = false;
    ECS::ChangeGate m_ParentGate;
    ECS::ChangeGate m_SkeletonRefGate;
    size_t m_MorphPartCount = 0;
    size_t m_ParentCount = 0;
    size_t m_SkeletonRefCount = 0;
    uint64 m_RuntimeCreateEpoch = 0;
};

} // namespace GameEngine::Engine::Renderer
