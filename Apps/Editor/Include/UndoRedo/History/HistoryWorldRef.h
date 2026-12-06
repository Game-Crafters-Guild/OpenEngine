#pragma once

#include "ECS/ECS.h"

namespace GameEngine::Editor
{
/// A world that an undo step keeps: the pointer and the handle run it had when the step was made.
/// A step never writes into a world that was replaced after it.
class HistoryWorldRef
{
public:
    HistoryWorldRef() = default;
    explicit HistoryWorldRef(ECS::World* world);

    /// The world while it is the one this reference was made from; null after it was replaced.
    ECS::World* Resolve() const;

private:
    ECS::World* m_World = nullptr;
    ECS::EntityHandleRun m_Run;
};
} // namespace GameEngine::Editor
