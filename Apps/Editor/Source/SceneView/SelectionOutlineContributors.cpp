#include "SceneView/SelectionOutlineContributors.h"

#include "Components/Rendering/MeshRenderer.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "SceneView/SceneViewEye.h"
#include "Types/Fnv1a.h"

#include <algorithm>

namespace GameEngine::Editor
{
namespace
{
bool OutlineListContains(std::span<const ECS::EntityHandle> entities, ECS::EntityHandle entity)
{
    return std::find(entities.begin(), entities.end(), entity) != entities.end();
}

// Active, and not hidden by the Scene View eye: a hidden selected entity keeps its gizmo and draws
// no outline, so the eye takes the mesh out of the way whatever the selection.
bool DrawsSelectionOutline(ECS::World& world, ECS::EntityHandle entity)
{
    return world.IsValid(entity) && ECS::Entity(&world, entity).IsEnabledInHierarchy() &&
           !IsHiddenInSceneView(world, entity);
}
} // namespace

void CollectSelectionOutlineContributors(ECS::World& world, const SelectionOutlineSources& sources,
                                         std::vector<ECS::EntityHandle>& outContributors)
{
    outContributors.clear();
    outContributors.reserve(sources.Selected.size() + sources.SelectedDescendants.size() +
                            sources.HoveredDescendants.size() + 1u);
    if (sources.IncludeSelected)
    {
        for (const ECS::EntityHandle entity : sources.Selected)
            if (DrawsSelectionOutline(world, entity))
                outContributors.push_back(entity);
        for (const ECS::EntityHandle descendant : sources.SelectedDescendants)
            if (!OutlineListContains(sources.Selected, descendant) && DrawsSelectionOutline(world, descendant))
                outContributors.push_back(descendant);
    }
    if (!sources.Hovered.IsValid())
        return;
    const auto listedAsSelected = [&](ECS::EntityHandle entity)
    { return sources.IncludeSelected && OutlineListContains(sources.Selected, entity); };
    if (!listedAsSelected(sources.Hovered) && DrawsSelectionOutline(world, sources.Hovered))
        outContributors.push_back(sources.Hovered);
    for (const ECS::EntityHandle descendant : sources.HoveredDescendants)
        if (!listedAsSelected(descendant) && DrawsSelectionOutline(world, descendant))
            outContributors.push_back(descendant);
}

uint64 AddOutlinedMeshToKey(uint64 key, const Components::MeshRenderer& renderer, bool isRendererEnabled,
                            const Rendering::MeshGPURegistry& meshes)
{
    const Rendering::MeshGPUEntry* entry = meshes.Find(Rendering::MeshGPUHandle(renderer.meshGpuHandleId));
    const uint64 contentHash = entry ? entry->contentHash : 0u;
    const bool drawable = entry && meshes.IsEntryDrawable(*entry);
    key = Hashing::Fnv1a64Value(key, renderer.meshGpuHandleId);
    key = Hashing::Fnv1a64Value(key, contentHash);
    return Hashing::Fnv1a64Value(key, (isRendererEnabled ? 1u : 0u) | (drawable ? 2u : 0u));
}

} // namespace GameEngine::Editor
