#pragma once

#include "Editor/Registries/EditorService.h"
#include "EditorChangeNotifications.h"

#include <memory>

namespace GameEngine::TerrainECS
{
class TerrainModifierSystem;
}

namespace GameEngine::Editor
{

struct EditorServiceContext;

/// The editor's side of the terrain modifiers: while the world is in Edit, the frame's modifier system measures the
/// walls of the flatten volumes (TerrainECS/FlattenWall/FlattenWall.h) for the Inspector's notice, the Terrain panel's
/// mark and the log. A world in Play measures none: the measure is for authoring.
class TerrainEditorHooks final : public IEditorService
{
  public:
    /// The editor service factory (EditorServiceRegistry): null with no terrain modifier system or no change
    /// notifications.
    static std::unique_ptr<IEditorService> Create(const EditorServiceContext& context);

    /// Turns the measure on. Each Play turns it off, from its PlayBegan notification to its PlayEnded one.
    TerrainEditorHooks(TerrainECS::TerrainModifierSystem& modifiers, EditorChangeNotifications& notifications);
    ~TerrainEditorHooks() override;

    TerrainEditorHooks(const TerrainEditorHooks&) = delete;
    TerrainEditorHooks& operator=(const TerrainEditorHooks&) = delete;

    void ReleaseSceneScoped(ECS::World& world) override;

  private:
    void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event);

    TerrainECS::TerrainModifierSystem& m_Modifiers;
    EditorChangeNotifications& m_Notifications;
    EditorChangeNotifications::SubscriptionToken m_StructureToken;
};

} // namespace GameEngine::Editor
