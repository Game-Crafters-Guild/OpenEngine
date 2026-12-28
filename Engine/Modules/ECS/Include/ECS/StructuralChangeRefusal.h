#pragma once

#include "ECS/ECS.h"

namespace GameEngine::ECS
{

class World;

namespace Detail
{
/// What a structural request of the thread does while a refusal holds. An immediate one throws, whatever the kind.
enum class RefusalKind : std::uint8_t
{
    /// A deferred request throws too.
    EachRequest,
    /// A hook runs, also while its entity is destroyed. A deferred request goes to the command buffer.
    ImmediateRequests,
    /// The hooks of World::Clear or ~World run. A deferred change of another entity does nothing: that entity goes too.
    WorldEnds,
    /// An entity is destroyed so that an undo can bring it back. A deferred change of another entity does nothing and
    /// logs a warning: the undo would not take it back.
    UndoableDestroy
};

/// A refusal of the structural requests of this thread on one World. A hook can change another World, and the hooks of
/// that one run on the same thread, so the records of a thread form a list on its stack: each names the one around it.
struct RefusalRecord
{
    const World* Owner = nullptr;
    /// The text of the refusal.
    const char* Reason = nullptr;
    RefusalKind Kind = RefusalKind::EachRequest;
    /// The entity that is destroyed: a request to destroy it or to take a component from it does nothing.
    EntityHandle Entity{};
    /// The component of the hook that runs, for the text. 0 for a refusal that no hook made.
    ComponentTypeId HookedComponent = 0;
    const RefusalRecord* Outer = nullptr;
};
} // namespace Detail

/// While it lives, each structural request of this thread on `world` throws std::logic_error with `reason`: a create, a
/// destroy, an add, a set or a removal of a component, a command push (deferred requests too), SetSingleton,
/// RemoveSingleton, Clear, ProcessCommands. Reads stay allowed. It nests and puts back the scope around it; other
/// threads are not affected.
class StructuralChangeRefusal
{
public:
    /// `reason` must outlive the refusal.
    StructuralChangeRefusal(const World& world, const char* reason);
    ~StructuralChangeRefusal();
    StructuralChangeRefusal(const StructuralChangeRefusal&) = delete;
    StructuralChangeRefusal& operator=(const StructuralChangeRefusal&) = delete;

private:
    Detail::RefusalRecord m_Record;
};

} // namespace GameEngine::ECS
