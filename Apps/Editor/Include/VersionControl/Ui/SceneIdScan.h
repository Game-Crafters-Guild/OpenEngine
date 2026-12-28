#pragma once

#include "ECS/ECS.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

// Finds the live entities that have given scene ids. A scene can hold far more entities than one frame can read, so
// the owner calls Step each frame until the scan ends.
class SceneIdScan final
{
  public:
    // Starts over, for the entities that are alive now.
    void Start(const ECS::World& world, const std::vector<std::string_view>& sceneIds);
    void Stop();
    bool IsRunning() const { return m_Next < m_Alive.size(); }

    // Reads up to `maxEntities` entities. True when the scan ends in this call.
    bool Step(const ECS::World& world, size_t maxEntities);

    // Invalid for an id that no live entity had, or that the scan did not look for.
    ECS::EntityHandle Find(std::string_view sceneId) const;
    // Tells the scan of an entity that got its scene id after the scan read the world.
    void Record(std::string_view sceneId, ECS::EntityHandle entity);

  private:
    std::vector<ECS::EntityHandle> m_Alive;
    size_t m_Next = 0;
    FastHashMap<std::string, ECS::EntityHandle, StringHash, std::equal_to<>> m_EntityById;
};

} // namespace GameEngine::Editor
