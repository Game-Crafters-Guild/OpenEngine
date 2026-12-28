#pragma once

#include "ECS/ECS.h"

#include <span>
#include <vector>

namespace GameEngine::Editor
{
/// The inspected entity's component types that show a section, sorted: what the inspector's rebuild detection
/// compares. Hidden types (the enable toggle's tag, the lazy Name, system-managed tags) change the entity's
/// archetype without changing anything the inspector shows.
class InspectorComponentSignature
{
  public:
    using HideFn = bool (*)(ECS::ComponentTypeId);

    /// Keeps the types of `components` that `hide` does not hide, sorted, and returns true when they differ
    /// from the last call's (the first call compares with an empty list). A call that finds the same types as
    /// the last asks the heap for nothing.
    bool Update(std::span<const ECS::ComponentTypeId> components, HideFn hide);

  private:
    std::vector<ECS::ComponentTypeId> m_Last;
    // Filled by each call and copied into m_Last on a change, so it keeps its capacity for the next call.
    std::vector<ECS::ComponentTypeId> m_Current;
};
} // namespace GameEngine::Editor
