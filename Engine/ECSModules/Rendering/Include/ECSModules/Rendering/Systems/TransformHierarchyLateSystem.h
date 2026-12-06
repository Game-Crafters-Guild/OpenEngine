#pragma once

#include "ECS/Systems.h"
#include "Types/Types.h"

#include <memory>

namespace GameEngine { namespace Engine::Renderer {

class TransformHierarchySystem;

// Where a scheduled TransformHierarchySystem puts itself, so its late pass reaches the same cache. The
// schedule builder makes each registration its own object, so the two systems share this slot instead.
// The hierarchy writes it at construction and clears it at destruction; a late pass then reads null.
struct TransformHierarchySlot {
    TransformHierarchySystem* System = nullptr;
};

// The hierarchy's late pass: TransformHierarchySystem::ResolveMovedRoots, after the systems that write a
// root's WorldTransform after the hierarchy (the physics and character writebacks, the navigation pose
// blend). A child of a root that one of them moved is then at the root's pose of the same frame.
class TransformHierarchyLateSystem : public ECS::ISystem {
public:
    explicit TransformHierarchyLateSystem(std::shared_ptr<TransformHierarchySlot> slot);

    const char* GetName() const override { return "TransformHierarchyLateSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;
    // The schedule holds no record of what a system reads, and this pass writes the WorldTransform of the
    // children of moved roots: no other system runs at the same time as it.
    bool RequiresExclusiveUpdate() const override { return true; }

private:
    std::shared_ptr<TransformHierarchySlot> m_Slot;
};

} } // namespace GameEngine::Engine::Renderer
