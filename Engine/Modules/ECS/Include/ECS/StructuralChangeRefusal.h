#pragma once

#include "ECS/ECS.h"

namespace GameEngine::ECS
{

class World;

/// While it lives, each structural request of this thread on `world` throws std::logic_error with `reason`, as in a
/// removal notification (World::RegisterOnRemove): a create, a destroy, an add, a set or a removal of a component, a
/// command push (deferred requests too), SetSingleton, RemoveSingleton, Clear, ProcessCommands. Reads stay allowed. It
/// nests and puts back the scope around it; other threads are not affected.
class StructuralChangeRefusal
{
public:
    /// `reason` must outlive the refusal.
    StructuralChangeRefusal(const World& world, const char* reason);
    ~StructuralChangeRefusal();
    StructuralChangeRefusal(const StructuralChangeRefusal&) = delete;
    StructuralChangeRefusal& operator=(const StructuralChangeRefusal&) = delete;

private:
    // The removal scope of this thread when the refusal began; the destructor puts it back.
    const World* m_SavedOwner = nullptr;
    EntityHandle m_SavedEntity{};
    bool m_SavedAll = false;
    const char* m_SavedReason = nullptr;
};

} // namespace GameEngine::ECS
