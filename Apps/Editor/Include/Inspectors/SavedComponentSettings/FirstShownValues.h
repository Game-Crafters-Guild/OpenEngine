#pragma once

#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/ECS.h"
#include "Types/FlatMap.h"

#include <compare>
#include <cstdint>
#include <span>
#include <tuple>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// The values that each component had when the Inspector first showed its entity. "Reset ... values" goes back to them.
/// They belong to a run of entity handles: each open of a scene starts a new run, in which the same handle can name
/// another entity, and Stop brings back the run of the scene that Play started from.
class FirstShownValues
{
  public:
    /// Keeps the present values of the components `types` of `entity`. A component that has kept values keeps them.
    /// `isEditing`: false from the start of Play until the edited scene is back. When it is true, the values of ended
    /// runs go, and the values that were first shown in Play, because Stop takes back what the game changed.
    void Remember(const ECS::World& world, ECS::EntityHandle entity, std::span<const ECS::ComponentTypeId> types,
                  bool isEditing);

    /// Gives the kept values of a component in the layout that its type has now. False when there are none, or when no
    /// field of them exists now. `log` gets the fields that are left out.
    bool Find(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type,
              std::vector<std::uint8_t>& outBytes, ECS::StoredRestoreLog* log = nullptr) const;

  private:
    struct Key
    {
        ECS::EntityHandleRun Run;
        ECS::EntityHandle Entity;
        ECS::ComponentTypeId Type = 0;

        std::strong_ordering operator<=>(const Key& other) const
        {
            return std::tie(Run.WorldId, Run.Epoch, Entity, Type) <=>
                   std::tie(other.Run.WorldId, other.Run.Epoch, other.Entity, other.Type);
        }
    };
    struct Values
    {
        ECS::ComponentLayoutRevision Layout = 0; // of Bytes
        std::vector<std::uint8_t> Bytes;
        bool IsOfPlay = false;
    };

    FlatMap<Key, Values> m_Values;
    ECS::EntityHandleRun m_LastRun;
    bool m_WasInPlay = false;
};

} // namespace GameEngine::Editor
