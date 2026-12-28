#include "Terrain/TerrainEditorHooks.h"

#include "Editor/Registries/EditorServiceRegistry.h"

#include "ECS/Systems.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include <memory>

namespace GameEngine::Editor
{

std::unique_ptr<IEditorService> TerrainEditorHooks::Create(const EditorServiceContext& context)
{
    auto* modifiers = context.Systems.GetSystem<TerrainECS::TerrainModifierSystem>();
    if (!modifiers || !context.Notifications)
        return nullptr;
    return std::make_unique<TerrainEditorHooks>(*modifiers, *context.Notifications);
}

TerrainEditorHooks::TerrainEditorHooks(TerrainECS::TerrainModifierSystem& modifiers,
                                       EditorChangeNotifications& notifications)
    : m_Modifiers(modifiers),
      m_Notifications(notifications),
      m_StructureToken(notifications.SubscribeWorldStructureChanged(
          [this](const EditorChangeNotifications::WorldStructureChangedEvent& event)
          { OnWorldStructureChanged(event); }))
{
    m_Modifiers.SetFlattenWallsMeasured(true);
}

TerrainEditorHooks::~TerrainEditorHooks()
{
    m_Notifications.Unsubscribe(m_StructureToken);
    m_Modifiers.SetFlattenWallsMeasured(false);
}

void TerrainEditorHooks::ReleaseSceneScoped(ECS::World& /*world*/)
{
    // The measure belongs to no scene.
}

void TerrainEditorHooks::OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event)
{
    if (event.change == EditorChangeNotifications::StructureChange::PlayBegan)
        m_Modifiers.SetFlattenWallsMeasured(false);
    else if (event.change == EditorChangeNotifications::StructureChange::PlayEnded)
        m_Modifiers.SetFlattenWallsMeasured(true);
}

} // namespace GameEngine::Editor
