#pragma once

#include "EditorChangeNotifications.h"

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <functional>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// Tells a person once for each subscene, until another scene opens, that a save of the open scene does not keep the
/// change that they made of an object of it (ShowSubsceneChangeNotice). A change is an edit of a component, a delete, a
/// move in the Hierarchy or a switch on or off. What the game changes in Play goes away at Stop and is not told. A
/// part of a prefab instance that is deleted, moved or switched is not told here: a change of its prefab does the same.
/// Main thread only.
class SubsceneChangeWatch final
{
  public:
    static SubsceneChangeWatch& Get();

    /// Listens to `notifications`. A channel is subscribed once, and it owns the subscriptions, so a destroyed channel
    /// takes them with it. The newest call sets `isInPlayMode` for every channel; an empty one means never.
    void Track(EditorChangeNotifications& notifications, std::function<bool()> isInPlayMode);

    /// The state of each subscene by its root. An object adds to it by its id, the id of its parent and its own switch.
    using StateBySubscene = FastHashMap<ECS::EntityHandle, uint64, ECS::EntityHandleHash>;

  private:
    void OnComponentChanged(const EditorChangeNotifications::ComponentChangedEvent& change);
    void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& change);
    bool IsInPlayMode() const { return m_IsInPlayMode && m_IsInPlayMode(); }
    // Starts with the present state of `world` when another scene opened since the last call. True when it did.
    bool StartForNewScene(ECS::World& world);
    void TellOnce(const ECS::World& world, ECS::EntityHandle subscene);

    std::vector<uint64> m_TrackedChannels;
    std::function<bool()> m_IsInPlayMode;
    ECS::EntityHandleRun m_Run;
    StateBySubscene m_StateBySubscene;
    std::vector<ECS::EntityHandle> m_Told;
};

/// The words of the editor about a change of an object of a subscene: the notice of SubsceneChangeWatch and the banner in
/// the Inspector.
void RegisterSubsceneChanges(EditorChangeNotifications& notifications, std::function<bool()> isInPlayMode);

} // namespace GameEngine::Editor
